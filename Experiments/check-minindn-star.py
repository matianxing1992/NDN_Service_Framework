#!/usr/bin/env python3
"""Verify a captured MiniNDN star before interpreting native inference timings."""

import argparse
from collections import defaultdict
import json
from pathlib import Path
import re


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def check_snapshot(config, snapshot):
    nodes = {row['id']: row for row in config['nodes']}
    router = 'router'
    leaves = set(nodes) - {router}
    group = config['network']['group']
    participants = [a for a in config['actors'] if a['kind'] in ('requester', 'provider')]
    endpoints = {a['node'] for a in participants}
    require(sum(a['kind'] == 'requester' for a in participants) == 1 and
            len(participants) >= 2 and len(participants) == len(endpoints) and
            endpoints <= leaves and all(not a['external'] for a in participants),
            'Requester and Providers require separate leaves')
    origins = defaultdict(set)
    origins[group] = set(nodes)
    for actor in config['actors']:
        if not actor['external']:
            for suffix in ('', '/KEY'):
                origins[actor['identity'] + suffix].add(actor['node'])
    for route in config['network'].get('routes', []):
        origins[route['prefix']].add(route['to'])
    require(set(snapshot) == set(nodes) and router in nodes and len(leaves) >= 2, 'node cover')
    require(len({row['socket'] for row in snapshot.values()}) == len(nodes), 'shared socket')
    traffic = {}
    for name, row in snapshot.items():
        require(row['socket'] == nodes[name]['nfd']['socket'] and
                row['host'] == nodes[name]['host'], 'NFD binding ' + name)
        peers = leaves if name == router else {router}
        addresses = {}
        for link in row['links']:
            peer = link['peer']
            require(peer in peers and link['peer_ip'] and link['ip'], 'bypass link ' + name)
            require(any(rev['peer'] == name and rev['peer_ip'] == link['ip'] and
                        rev['ip'] == link['peer_ip'] for rev in snapshot[peer]['links']),
                    'asymmetric link ' + name)
            # iproute2 formats this host's 50 us netem setting as 49 us after
            # conversion to scheduler ticks. Check the requested value separately.
            require(link['delay'] == '0.05ms' and link['bw'] == 1000 and
                    re.search(r'\bdelay (?:(?:49|50)(?:\.0+)?us|0\.050*ms)\b', link['qdisc']) and
                    not re.search(r'\bloss\b', link['qdisc']) and
                    re.search(r'\brate (?:1Gbit|1000Mbit)\b', link['class']),
                    'link parameters ' + name)
            addresses[link['peer_ip'] + ':' + str(nodes[peer]['nfd']['port'])] = peer
        require(len(row['links']) == len(peers) and set(addresses.values()) == peers,
                'adjacency ' + name)
        faces = {}
        for line in row['face'].splitlines():
            match = re.search(r'faceid=(\d+)\s+remote=(\S+)', line)
            if not match:
                continue
            face, uri = match.groups()
            if uri.startswith(('unix://', 'internal://', 'null://', 'contentstore://', 'fd://')):
                continue
            protocol, _, addr = uri.partition('://')
            require(protocol == 'udp4' and addr in addresses, 'bypass face ' + name + ' ' + uri)
            peer = addresses[addr]
            require(peer not in faces.values(), 'duplicate link face ' + name)
            faces[face] = peer
            pairs = re.findall(r'(?:in|out)=\{(\d+)i (\d+)d (\d+)n (\d+)B\}', line)
            require(len(pairs) == 2, 'face counters ' + name)
            traffic[name, peer] = (face, [int(v) for pair in pairs for v in pair])
        require(set(faces.values()) == peers, 'face cover ' + name)
        require(any(line.startswith('prefix=' + group + ' strategy=/localhost/nfd/strategy/multicast')
                    for line in row['strategy'].splitlines()), 'group strategy ' + name)
        rib, fib = defaultdict(set), defaultdict(set)
        for prefix, face in re.findall(r'prefix=(\S+)\s+nexthop=(\d+)', row['route']):
            if face in faces:
                rib[prefix].add(faces[face])
        for prefix, hops in re.findall(r'(\S+)\s+nexthops=\{([^}]*)\}', row['fib']):
            fib[prefix].update(faces[f] for f in re.findall(r'faceid=(\d+)', hops) if f in faces)
        for prefix, owners in origins.items():
            expected = {owner if name == router else router for owner in owners - {name}}
            if expected:
                require(rib[prefix] == expected and fib[prefix] == expected,
                        f'next hop {name} {prefix} expected {expected} rib {rib[prefix]} fib {fib[prefix]}')
    return traffic


def check(config, before, after):
    initial = check_snapshot(config, before)
    final = check_snapshot(config, after)
    delta = {}
    for edge, (face, counters) in final.items():
        old, values = initial[edge]
        increments = [new - start for new, start in zip(counters, values)]
        require(face == old and min(increments) >= 0, 'face changed ' + str(edge))
        keys = [direction + kind for direction in ('in', 'out')
                for kind in ('Interests', 'Data', 'Nacks', 'Bytes')]
        delta['/'.join(edge)] = dict(zip(keys, increments))
    for actor in config['actors']:
        if actor['external'] or actor['node'] == 'router':
            continue
        counts = delta['router/' + actor['node']]
        require(counts['inBytes'] and counts['outBytes'] and
                counts['inInterests'] + counts['outInterests'] and
                counts['inData'] + counts['outData'], 'missing relay traffic ' + actor['node'])
    return delta


def verify_tensor(directory, config, before):
    """Find one cold tensor exchange on two different router faces in a debug run."""
    producers = {a['identity']: a['node'] for a in config['actors'] if a['kind'] == 'provider'}
    peers = {face: peer for (node, peer), (face, _) in check_snapshot(config, before).items()
             if node == 'router' and peer in producers.values()}
    event = re.compile(r'on(IncomingInterest|OutgoingInterest|IncomingData|OutgoingData) '
                       r'(?:in|out)=\(?(\d+)\S* (?:interest|data)=(\S+)')
    pending = {}
    forwarded = {}
    with (directory / 'nfd.router.log').open(errors='replace') as stream:
        for line in stream:
            if '/NDNSF-DI/tensor/' not in line:
                continue
            miss = re.search(r'onContentStoreMiss interest=(\S+)', line)
            if miss and miss[1] in pending:
                pending[miss[1]]['miss'] = True
            match = event.search(line)
            if not match:
                continue
            kind, face, name = match.groups()
            owner = producers.get(name.split('/NDNSF-DI/tensor/')[0])
            if not owner or face not in peers or '/DATA/' not in name:
                continue
            if kind == 'IncomingInterest' and peers[face] != owner:
                pending[name] = dict(consumer=peers[face], producer=owner, name=name)
            elif kind == 'OutgoingInterest' and name in pending:
                row = pending[name]
                if peers[face] == owner and row.get('miss'):
                    # NFD logs the implicit digest only on the Interest.
                    forwarded[re.sub(r'/sha256digest=[0-9a-f]{64}$', '', name)] = row
                    row['forwarded'] = True
            elif name in forwarded:
                row = forwarded[name]
                if kind == 'IncomingData' and peers[face] == owner:
                    row['returned'] = True
                if kind == 'OutgoingData' and peers[face] == row['consumer'] and row.get('returned'):
                    return row
    raise ValueError('missing fresh tensor Interest/Data across distinct Provider faces')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--trace', action='store_true', help='check a diagnostic NFD debug trace')
    args = parser.parse_args()
    directory = args.directory
    def load(name):
        return json.loads((directory / (name + '.json')).read_text())
    config = (load('configuration') if (directory / 'configuration.json').exists()
              else load('result')['deployment'])
    before = load('forwarding-before')
    result = check(config, before, load('forwarding-after'))
    if args.trace:
        result['tensor'] = verify_tensor(directory, config, before)
    print(json.dumps(result))
