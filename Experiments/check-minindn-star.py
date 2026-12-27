#!/usr/bin/env python3
"""Verify a MiniNDN star or a two-site training tree from captured forwarding evidence."""

import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def training_config(record):
    """Use the installed training launcher's declared actors, including dormant leaves."""
    require(record['schema'] == 'ndnsf-di-installed-training-minindn-v1', 'training record')
    ids = record['identities']
    require(len(ids['providers']) == record['providers'], 'training Provider cover')
    actors = [dict(kind=kind, identity=ids[kind], node=node, external=False)
              for kind, node in [('controller', 'router'), ('authority', 'router'),
                                 ('requester', 'requester')]]
    actors.extend(dict(kind='provider', identity=identity, node=f'provider{i}', external=False,
                       skipped=record['scenario'] == 'missing-member' and i == 1)
                  for i, identity in enumerate(ids['providers']))
    nodes = [dict(id=name, host=name, nfd=dict(socket=f'/run/nfd/{name}.sock', port=6363))
             for name in record['topology_nodes']]
    config = dict(nodes=nodes, actors=actors, network=dict(group=ids['group']), training=True)
    if 'sites' in record:
        sites = record['sites']
        require(sites in ('fast', 'constrained') and record['providers'] == 4 and
                record['scenario'] == 'normal' and record.get('dataset') == 'qwen' and
                record.get('mode') in ('sync-dp', 'fedavg') and record.get('placement') == 'fixed',
                'two sites require four fixed Qwen training roles')
        if record['mode'] == 'fedavg':
            local, rounds = record.get('local_steps'), record.get('rounds')
            require(record.get('optimizer') in ('sgd', 'local-adamw') and
                    type(record.get('steps')) is int and
                    record['steps'] == 0 and type(local) is int and local > 0 and
                    type(rounds) is int and rounds > 0 and local * rounds == 32,
                    'invalid two-site FedAvg schedule')
        topology = Path(__file__).parent / 'Topology' / f'qwen-cpu-sites-{sites}.conf'
        require(record.get('topology_sha256') == 'sha256:' + hashlib.sha256(
            topology.read_bytes()).hexdigest(), 'site topology digest')
        expected = {'router', 'router2'} | {a['node'] for a in actors}
        require(len(nodes) == len(expected) and set(record['topology_nodes']) == expected and
                len({a['identity'] for a in actors}) == len(actors), 'site node or actor cover')
        # The launcher takes the first snapshot before filling the per-request receipts.
        config.update(sites=sites, phases=record['phases'], repeat=record['verify_repeat'])
    else:
        require('router2' not in record['topology_nodes'], 'missing site configuration')
    return config


def access_router(config, leaf):
    return 'router2' if config.get('sites') and leaf in ('provider2', 'provider3') else 'router'


def check_snapshot(config, snapshot):
    nodes = {row['id']: row for row in config['nodes']}
    router = 'router'
    routers = {router, 'router2'} if config.get('sites') else {router}
    leaves = set(nodes) - routers
    group = config['network']['group']
    participants = [a for a in config['actors'] if a['kind'] in ('requester', 'provider')]
    endpoints = {a['node'] for a in participants}
    require(sum(a['kind'] == 'requester' for a in participants) == 1 and
            len(participants) >= 2 and len(participants) == len(endpoints) and
            endpoints <= leaves and all(not a['external'] for a in participants),
            'Requester and Providers require separate leaves')
    origins = defaultdict(set)
    training = config.get('training', False)
    origins[group] = endpoints if training else set(nodes)
    for actor in config['actors']:
        if not actor['external']:
            for suffix in ('', '/KEY'):
                origins[actor['identity'] + suffix].add(actor['node'])
    for route in config['network'].get('routes', []):
        origins[route['prefix']].add(route['to'])
    require(set(snapshot) == set(nodes) and router in nodes and len(leaves) >= 2, 'node cover')
    if training:
        fields = {'host', 'socket', 'pid', 'netns', 'status', 'links', 'face', 'route', 'fib',
                  'strategy'}
        require(all(fields <= row.keys() for row in snapshot.values()),
                'training snapshot lacks NFD or interface evidence')
        for row in snapshot.values():
            require(all({'peer', 'interface', 'ip', 'peer_ip', 'bw', 'delay', 'class', 'qdisc'}
                        <= link.keys() and link['interface'] and
                        all(type(link.get(k)) is int and link[k] >= 0 for k in ('rxBytes', 'txBytes'))
                        for link in row['links']), 'missing training link evidence')
            require(len({link['interface'] for link in row['links']}) == len(row['links']),
                    'duplicate training interface')
        for key in ('pid', 'netns'):
            require(len({row[key] for row in snapshot.values()}) == len(nodes), 'shared NFD ' + key)
    require(len({row['socket'] for row in snapshot.values()}) == len(nodes), 'shared socket')
    fast_port = nodes[router].get('fast_tensor_port')
    providers = {a['node']: a['identity'] + '/NDNSF-DI/tensor'
                 for a in participants if a['kind'] == 'provider'}
    traffic = {}
    for name, row in snapshot.items():
        require(row['socket'] == nodes[name]['nfd']['socket'] and
                row['host'] == nodes[name]['host'], 'NFD binding ' + name)
        if training:
            require(row['pid'] > 0 and row['netns'] and row['status'].strip() and
                    'local=unix://' + row['socket'] + ' ' in row['face'], 'NFD status ' + name)
        if name in routers:
            peers = {leaf for leaf in leaves if access_router(config, leaf) == name} | (routers - {name})
        else:
            peers = {access_router(config, name)}
        addresses = {}
        for link in row['links']:
            peer = link['peer']
            require(peer in peers and link['peer_ip'] and link['ip'], 'bypass link ' + name)
            require(any(rev['peer'] == name and rev['peer_ip'] == link['ip'] and
                        rev['ip'] == link['peer_ip'] for rev in snapshot[peer]['links']),
                    'asymmetric link ' + name)
            # Check the declaration and tc independently. Scheduler ticks may
            # truncate netem's reported delay by one microsecond.
            constrained = config.get('sites') == 'constrained' and name in routers and peer in routers
            delay = (r'(?:1999|2000)(?:\.0+)?us|1\.9990*ms|2(?:\.0+)?ms' if constrained else
                     r'(?:49|50)(?:\.0+)?us|0\.050*ms')
            rate = '100Mbit' if constrained else '1Gbit|1000Mbit'
            require((link['delay'], link['bw']) == (('2ms', 100) if constrained else ('0.05ms', 1000))
                    and re.search(rf'\bdelay (?:{delay})\b', link['qdisc'])
                    and not re.search(r'\bloss\b', link['qdisc'])
                    and re.search(rf'\brate (?:{rate})\b', link['class']),
                    'link parameters ' + name)
            if 'mtu' in config.get('platform', {}):
                require(link.get('mtu') == config['platform']['mtu'], 'link MTU ' + name)
            addresses[link['peer_ip'] + ':' + str(nodes[peer]['nfd']['port'])] = peer
        require(len(row['links']) == len(peers) and set(addresses.values()) == peers,
                'adjacency ' + name)
        if fast_port and name in providers:
            addresses[row['links'][0]['peer_ip'] + ':' + str(fast_port)] = 'fast.router'
            peers.add('fast.router')
        faces = {}
        if config.get('platform', {}).get('forwarder') == 'fast':
            routes = defaultdict(set)
            for line in row['fast'].splitlines():
                fields = line.split()
                if fields[0] == 'face':
                    _, face, addr, ii, di, bi, io, do, bo, drops = fields
                    require(addr in addresses and face not in faces and drops == '0',
                            'Fast forwarding link ' + name)
                    faces[face] = addresses[addr]
                    traffic[name, faces[face]] = (face, list(map(int, [ii, di, 0, bi, io, do, 0, bo])))
                if fields[0] == 'route':
                    routes[fields[2]].add(faces[fields[1]])
            require(set(faces.values()) == peers and len(faces) == len(peers), 'Fast faces ' + name)
            expected = {prefix: {owner if name == router else router for owner in owners - {name}}
                        for prefix, owners in origins.items() if owners - {name}}
            require(routes == expected, 'Fast next hops ' + name)
            continue
        for line in row['face'].splitlines():
            match = re.search(r'faceid=(\d+)\s+remote=(\S+)', line)
            if not match:
                continue
            face, uri = match.groups()
            if uri.startswith(('unix://', 'internal://', 'null://', 'contentstore://', 'fd://')):
                continue
            protocol, _, addr = uri.partition('://')
            # Stock MiniNDN creates idle Ethernet and IP multicast faces on each link.
            if training and 'multi-access' in line and re.fullmatch(
                    r'ether://\[01:00:5e:00:17:aa\]|udp4://224\.0\.23\.170:56363|'
                    r'udp6://\[ff02::1234%[^]]+\]:56363', uri):
                require('in={0i 0d 0n 0B} out={0i 0d 0n 0B}' in line,
                        'unexpected multicast traffic ' + name)
                continue
            require(protocol == 'udp4' and addr in addresses, 'bypass face ' + name + ' ' + uri)
            peer = addresses[addr]
            if training:
                local = next(link['ip'] for link in row['links'] if link['peer'] == peer)
                require(f'local=udp4://{local}:6363 ' in line, 'wrong local face ' + name)
            require(face not in faces and peer not in faces.values(), 'duplicate link face ' + name)
            faces[face] = peer
            pairs = re.findall(r'(?:in|out)=\{(\d+)i (\d+)d (\d+)n (\d+)B\}', line)
            require(len(pairs) == 2, 'face counters ' + name)
            traffic[name, peer] = (face, [int(v) for pair in pairs for v in pair])
        require(set(faces.values()) == peers, 'face cover ' + name)
        sync = group + '/v=3' if training else group
        require(any(line.startswith('prefix=' + sync + ' strategy=/localhost/nfd/strategy/multicast')
                    for line in row['strategy'].splitlines()), 'group strategy ' + name)
        if training:
            for prefix in [group] + [a['identity'] for a in config['actors']]:
                require(f'prefix={prefix} strategy=/localhost/nfd/strategy/best-route/'
                        in row['strategy'], f'Data strategy {name} {prefix}')
        rib, fib = defaultdict(set), defaultdict(set)
        for prefix, face in re.findall(r'prefix=(\S+)\s+nexthop=(\d+)', row['route']):
            if face in faces:
                rib[prefix].add(faces[face])
        for prefix, hops in re.findall(r'(\S+)\s+nexthops=\{([^}]*)\}', row['fib']):
            fib[prefix].update(faces[f] for f in re.findall(r'faceid=(\d+)', hops) if f in faces)
        if fast_port and name in providers:
            for remote, tensor_prefix in providers.items():
                if remote != name:
                    require(rib[tensor_prefix] == fib[tensor_prefix] == {'fast.router'},
                            'missing Fast tensor route ' + name + ' ' + tensor_prefix)
        for prefix, owners in origins.items():
            # A leaf has one path. At a router all remote-site origins share
            # the inter-router next hop, including multicast group members.
            expected = {owner if owner in peers else
                        access_router(config, owner if name in routers else name)
                        for owner in owners - {name}}
            if expected or config.get('sites'):
                require(rib[prefix] == expected and fib[prefix] == expected,
                        f'next hop {name} {prefix} expected {expected} rib {rib[prefix]} fib {fib[prefix]}')
    return traffic


def check_site_rounds(config, before, delta):
    """Bound disjoint verify/evaluate windows by the full interface deltas."""
    providers = config['phases'].get('providers', [])
    expected = [(i, a['node'], a['identity']) for i, a in enumerate(
        a for a in config['actors'] if a['kind'] == 'provider')]
    require([(p.get('role'), p.get('node'), p.get('identity')) for p in providers] == expected and
            all(p.get('pid', 0) > 0 and not p.get('skipped') for p in providers),
            'site Provider assignment')
    actors = {'nfd/' + name: row['pid'] for name, row in before.items()}
    actors.update({p['node']: p['pid'] for p in providers})
    interfaces = {}
    remaining = {}
    routers = ('router', 'router2')
    for name in routers:
        for link in before[name]['links']:
            interface = link['interface']
            require(interface + '/tx' not in remaining, 'ambiguous router interface')
            if link['peer'] in routers:
                interfaces[name] = interface
            for direction in ('rx', 'tx'):
                remaining[interface + '/' + direction] = delta[name + '/' + link['peer']][
                    direction + 'Bytes']
    rounds = config['phases'].get('rounds', [])
    require(len(rounds) == config['repeat'] > 0, 'missing site rounds')
    for index, request in enumerate(rounds, 1):
        require(request.get('round') == index, 'site round order')
        for phase, receipt in (('verify', request), ('evaluate', request.get('evaluate', {}))):
            require(all(receipt.get('actors', {}).get(name, {}).get('pid') == pid
                        for name, pid in actors.items()), 'missing site actors ' + phase)
            counters = receipt.get('routerBytes', {})
            require(counters.keys() == remaining.keys(), 'site interface cover ' + phase)
            for key, value in counters.items():
                require(type(value) is int and 0 <= value <= remaining[key],
                        'site interface byte window ' + key)
                remaining[key] -= value
            # Each direction contributes one TX count. The peer RX is a separate
            # observation because the two namespaces are sampled at different times.
            measured = {}
            for source, peer in (routers, routers[::-1]):
                tx = counters[interfaces[source] + '/tx']
                rx = counters[interfaces[peer] + '/rx']
                if phase == 'verify':
                    require(tx and rx, 'missing site traffic ' + source)
                measured[source + '/' + peer] = dict(txBytes=tx, rxBytes=rx)
            require(receipt.get('siteBytes') == measured, 'site byte direction ' + phase)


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
        if config.get('training'):
            name, peer = edge
            require(all(before[name][k] == after[name][k] for k in ('pid', 'netns')),
                    'NFD changed ' + name)
            start, end = [next(link for link in snap[name]['links'] if link['peer'] == peer)
                          for snap in (before, after)]
            require(all(start[k] == end[k] for k in ('interface', 'ip', 'peer_ip')),
                    'link changed ' + str(edge))
            for counter in ('rxBytes', 'txBytes'):
                change = end[counter] - start[counter]
                require(change >= 0, 'link counter reset ' + str(edge))
                delta['/'.join(edge)][counter] = change
    for actor in config['actors']:
        if actor['external'] or actor['node'] == 'router' or (config.get('training') and
                                                              actor.get('skipped')):
            continue
        if actor['kind'] == 'provider' and (actor['node'], 'fast.router') in final:
            tensor = delta[actor['node'] + '/fast.router']
            require(tensor['outInterests'] + tensor['inInterests'] and
                    tensor['inData'] + tensor['outData'], 'missing Fast tensor traffic')
        router = access_router(config, actor['node'])
        counts = delta[router + '/' + actor['node']]
        if config.get('training'):
            for link in (counts, delta[actor['node'] + '/' + router]):
                require(link['rxBytes'] and link['txBytes'] and link['inBytes'] and link['outBytes'],
                        'missing link traffic ' + actor['node'])
        require(counts['inBytes'] and counts['outBytes'] and
                counts['inInterests'] + counts['outInterests'] and
                counts['inData'] + counts['outData'], 'missing relay traffic ' + actor['node'])
    if config.get('sites'):
        for edge in ('router/router2', 'router2/router'):
            require(all(delta[edge][key] for key in ('inInterests', 'outInterests', 'inData',
                                                     'outData', 'inBytes', 'outBytes')),
                    'missing inter-router NFD traffic ' + edge)
        check_site_rounds(config, before, delta)
    return delta


def cs_delta(config, before, after):
    """Keep the all-prefix counters separate from per-name debug evidence."""
    if not any('cs' in row for snapshot in (before, after) for row in snapshot.values()):
        require(not any(n['nfd'].get('cs_max_packets') for n in config['nodes']),
                'missing CS counters')
        return {}
    result = {}
    for node in config['nodes']:
        name = node['id']
        cap = node['nfd'].get('cs_max_packets', 0)
        rows = []
        for snapshot in (before, after):
            info = dict(re.findall(r'(\w+)\s*=\s*(\w+)', snapshot[name].get('cs', '')))
            require(info.get('capacity') == str(cap) and int(info['nEntries']) <= cap,
                    'CS capacity ' + name)
            if 'fast' in snapshot[name]:
                require(int(info['nBytes']) <= 64 * 1024 * 1024 and info['invalid'] == '0',
                        'Fast CS or invalid frames ' + name)
            elif cap:
                require(info.get('admit') == info.get('serve') == 'on', 'CS disabled ' + name)
            rows.append(info)
        delta = {k: int(rows[1][k]) - int(rows[0][k]) for k in ('nHits', 'nMisses')}
        require(min(delta.values()) >= 0, 'CS reset ' + name)
        if 'fast' in after[name]:
            delta.update({k: int(rows[1][k]) - int(rows[0][k]) for k in ('nEvicted', 'aggregated')})
            delta['bytes'] = int(rows[1]['nBytes'])
        result[name] = dict(delta, capacity=cap, entries=int(rows[1]['nEntries']))
    return result


def verify_fast(directory, config, before, trace):
    """Match a bare packet on both leaf NFDs when DEBUG logs are available."""
    log = (directory / 'fast.router.log').read_text()
    totals = re.search(r'^FASTNDN_UDP (.+)$', log, re.MULTILINE)
    require(totals, 'missing Fast closeout counters')
    result = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', totals[1])}
    require(result['interests'] and result['data'] and not result['invalid'], 'Fast forwarding')
    if not trace:
        return result
    producers = {a['identity']: a['node'] for a in config['actors'] if a['kind'] == 'provider'}
    received = defaultdict(set)
    sent = defaultdict(set)
    for (node, peer), (face, _) in check_snapshot(config, before).items():
        if peer != 'fast.router':
            continue
        event = re.compile(r'on(Incoming|Outgoing)Data (?:in|out)=\(?' + face +
                           r'(?!\d)\S* data=(\S+)')
        with (directory / ('nfd.' + node + '.log')).open(errors='replace') as stream:
            for line in stream:
                match = event.search(line)
                if match and '/NDNSF-DI/tensor/' in match[2] and '/DATA/' in match[2]:
                    (sent if match[1] == 'Outgoing' else received)[match[2]].add(node)
    for name, sources in sent.items():
        owner = producers.get(name.split('/NDNSF-DI/tensor/')[0])
        if sources == {owner} and received[name] - sources:
            result['tensor'] = dict(name=name, producer=owner, consumers=sorted(received[name]))
            return result
    raise ValueError('missing matching Fast Data across Provider leaves')


def verify_tensor(directory, config, before):
    """Find one cold tensor exchange on two different router faces in a debug run."""
    producers = {a['identity']: a['node'] for a in config['actors'] if a['kind'] == 'provider'}
    peers = {face: peer for (node, peer), (face, _) in check_snapshot(config, before).items()
             if node == 'router' and peer in producers.values()}
    event = re.compile(r'on(IncomingInterest|OutgoingInterest|IncomingData|OutgoingData) '
                       r'(?:in|out)=\(?(\d+)\S* (?:interest|data)=(\S+)')
    pending = {}
    forwarded = {}
    first = None
    # Only a Data arrival followed by sends on distinct pending downstream
    # faces proves multicast. A CS hit starts a separate response.
    waiting = defaultdict(set)
    deliveries = {}
    upstream = defaultdict(int)
    evidence = {}
    with (directory / 'nfd.router.log').open(errors='replace') as stream:
        for line in stream:
            if '/NDNSF-DI/tensor/' not in line:
                continue
            miss = re.search(r'onContentStoreMiss interest=(\S+)', line)
            if miss and miss[1] in pending:
                pending[miss[1]]['miss'] = True
            hit = re.search(r'onContentStoreHit .*?interest=(\S+)', line)
            if hit:
                name = hit[1]
                if name in waiting:
                    requested = waiting.pop(name)
                    previous = deliveries.pop(name, None)
                    if previous and previous[0] == 'multicast' and len(requested) == 1:
                        # A retry on the original face is not cross-consumer reuse.
                        original = previous[2]
                        if original and requested.isdisjoint(original):
                            deliveries[name] = ('cs', requested, set(), original)
            match = event.search(line)
            if not match:
                continue
            kind, face, name = match.groups()
            owner = producers.get(name.split('/NDNSF-DI/tensor/')[0])
            if not owner or face not in peers or '/DATA/' not in name:
                continue
            if '/op/TENSOR_PARTIAL/' in name and '/sha256digest=' not in name:
                if kind == 'IncomingInterest' and peers[face] != owner:
                    waiting[name].add(face)
                elif kind == 'OutgoingInterest':
                    deliveries.pop(name, None)
                    if peers[face] == owner:
                        upstream[name] += 1
                elif kind == 'IncomingData' and peers[face] == owner and upstream[name]:
                    deliveries[name] = ('multicast', waiting.pop(name, set()), set(), set())
                elif kind == 'OutgoingData' and name in deliveries:
                    source, requested, sent, original = deliveries[name]
                    if face in requested:
                        sent.add(face)
                    if len(sent) >= (2 if source == 'multicast' else 1):
                        row = dict(name=name, producer=owner, upstream_interests=upstream[name],
                                   consumers=sorted(peers[f] for f in sent))
                        if original:
                            row['original_consumers'] = sorted(peers[f] for f in original)
                        evidence.setdefault(source, row)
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
                    if first is None:
                        first = dict(row)
    require(first is not None, 'missing fresh tensor Interest/Data across distinct Provider faces')
    return dict(first, **evidence)


def gradient_events(lines, peers, expected):
    """Join router events to the exact packet names declared by the Producers."""
    event = re.compile(r'on(IncomingInterest|OutgoingInterest|IncomingData|OutgoingData|'
                       r'ContentStoreHit|InterestFinalize|DataUnsolicited) '
                       r'(?:(?:in|out)=(?:\((\d+)[^)]*\)|(\d+)) )?'
                       r'(interest|data|matching)=(\S+)(?: nonce=(\S+))?')
    packets = defaultdict(list)
    qualified = {}
    for line in lines:
        if '/op/GRADIENT' not in line or ' reaching-producer-region' in line:
            continue
        match = event.search(line)
        if not match:
            continue
        kind, endpoint, face, field, name, nonce = match.groups()
        if field == 'matching':
            kind = 'PitMatch'
        # The implicit packet digest is printed on the Interest only. Never
        # combine Interests for conflicting wire packets under the same name.
        if kind == 'DataUnsolicited':
            require(' decision=drop' in line, 'unexpected unsolicited Data policy')
        elif kind not in ('IncomingData', 'OutgoingData'):
            base = re.sub(r'/sha256digest=[0-9a-f]{64}$', '', name)
            require(qualified.setdefault(base, name) == name, 'conflicting gradient Interests')
            name = base
        require(name in expected, 'unexpected gradient name ' + name)
        peer = None if not (endpoint or face) else peers.get(endpoint or face)
        packets[name].append((kind, peer, nonce))
    return packets


def gradient_packet(events, owner, readers, site_event=None):
    """Count distinct first deliveries, with one response per CS hit or upstream Data."""
    waiting = {}
    delivered = set()
    pending = set()
    seen = set()
    forwarded = False
    response = None
    extra = False
    valid = True
    arrivals = upstream = retries = pit = cs = hits = 0
    duplicates = discarded = redundant = repeated = site_data = 0
    for kind, peer, nonce in events:
        # Count every Data on the inter-site face, including late returns.
        # PIT matches, CS hits and logical readers are not wire packets.
        if kind == site_event and peer == 'router2':
            site_data += 1
        # A second upstream Interest can return after the PIT was satisfied.
        # NFD either drops it or matches the satisfied PIT before expiry.
        if extra or kind in ('PitMatch', 'DataUnsolicited'):
            if kind == 'DataUnsolicited':
                valid &= extra and peer == owner
                discarded += 1
            else:
                valid &= kind == 'PitMatch' and (extra or bool(pending))
            extra = False
            continue
        if kind == 'IncomingInterest':
            valid &= peer in readers and not pending and nonce is not None
            retries += peer in seen
            seen.add(peer)
            waiting[peer] = nonce
        elif kind == 'OutgoingInterest':
            valid &= peer == owner and nonce is not None and nonce in waiting.values()
            upstream += 1
            forwarded = True
        elif kind == 'IncomingData':
            arrivals += 1
            valid &= peer == owner and not pending and arrivals <= upstream
            if not waiting:
                valid &= bool(delivered)
                redundant += 1
                extra = True
                continue
            valid &= forwarded
            pending = set(waiting)
            repeated += pending <= delivered
            waiting.clear()
            forwarded = False
            response = 'first'
        elif kind == 'ContentStoreHit':
            hits += 1
            valid &= (bool(delivered) and not forwarded and not pending and
                      len(waiting) == 1 and nonce is not None and nonce in waiting.values())
            pending = set(waiting)
            waiting.clear()
            response = 'cache'
        elif kind == 'OutgoingData':
            valid &= peer in pending
            pending.discard(peer)
            if peer in delivered:
                duplicates += 1
            elif response == 'first':
                response = 'multicast'
            elif response == 'cache':
                cs += 1
            elif response == 'multicast':
                pit += 1
            if peer in readers:
                delivered.add(peer)
        elif kind == 'InterestFinalize':
            valid &= not waiting and not pending and not forwarded
    complete = (valid and not extra and delivered == set(readers) and not pending and
                not waiting and not forwarded and arrivals > 0)
    row = dict(complete=complete, arrivals=arrivals, upstream=upstream, retries=retries,
               readers=sorted(delivered), duplicates=duplicates, hits=hits,
               redundant=redundant, discarded=discarded, repeated=repeated,
               pitSaved=pit if complete else 0, csSaved=cs if complete else 0)
    if site_event:
        row['siteData'] = site_data
    return row


def verify_gradients(directory, config, before, record):
    """Verify each numerical edge against its receipts and observable router faces."""
    trace = record['gradientTrace']
    log = directory / 'nfd.router.log'
    require(trace['complete'] and log.stat().st_size == trace['bytes'] < trace['maxBytes'],
            'incomplete router log')
    request, = record['phases']['rounds']
    request_id = request['training_request_id']
    providers = record['identities']['providers']
    steps = record['steps']
    require(len(providers) == 4 and steps > 0 and request['exit'] == 0 and
            request['evaluate']['exit'] == 0, 'four successful training roles required')
    sites = record.get('sites')
    nodes = {f'provider{i}' for i in range(4)}
    hierarchical = record.get('hierarchical', False)
    require(type(hierarchical) is bool, 'gradient reduction strategy')
    if hierarchical:
        routes = {(f'provider{writer}', kind): {f'provider{reader}'}
                  for kind, writer, reader in (
                      ('GRADIENT_UP', 1, 0), ('GRADIENT_UP', 3, 2),
                      ('GRADIENT_GROUP', 0, 2), ('GRADIENT_GROUP', 2, 0),
                      ('GRADIENT_DOWN', 0, 1), ('GRADIENT_DOWN', 2, 3))}
    else:
        routes = {(node, 'GRADIENT'): nodes - {node} for node in nodes}
    # Router A sees the two B-side Providers through a single face. Traffic
    # between them stays on B and only their application receipts attest it.
    hop = {node: node for node in nodes}
    if sites:
        hop.update(provider2='router2', provider3='router2')
    peers = {face: peer for (node, peer), (face, _) in check_snapshot(config, before).items()
             if node == 'router' and peer in hop.values()}
    require(set(peers.values()) == set(hop.values()), 'gradient face cover')
    objects = {}
    publications = set()
    reads = defaultdict(list)
    expected = set()
    for i, producer in enumerate(providers):
        node = 'provider' + str(i)
        role = 'trainer-' + str(i)
        versions = set()
        with (directory / f'provider-{i}.log').open() as stream:
            for line in stream:
                if 'NDNSF_DI_DEPENDENCY_OBJECT ' in line:
                    fields = dict(re.findall(r'(\w+)=(\S+)', line))
                    name = fields['planned_name'].replace('/8=', '/')
                    if '/op/GRADIENT' not in name:
                        continue
                    require(fields['session'] == request_id and fields['status'] == 'ok' and
                            '/role/' + fields['producer'] + '/' in name, 'gradient receipt ' + name)
                    if fields['direction'] == 'publish-exact-ndn':
                        require(fields['producer'] == role and name not in publications,
                                'gradient Producer ' + name)
                        publications.add(name)
                    else:
                        require(fields['direction'] == 'fetch-exact-ndn' and fields['consumer'] == role,
                                'gradient consumer ' + name)
                        reads[name].append(node)
                if 'NDNSF_DI_TENSOR_ENVELOPE ' not in line:
                    continue
                envelope = json.loads(line.split('NDNSF_DI_TENSOR_ENVELOPE ', 1)[1])
                operation = envelope['operation']
                if not operation.startswith('GRADIENT'):
                    continue
                require((node, operation) in routes, 'unexpected gradient writer or operation')
                name = envelope['dataName'].replace('/8=', '/')
                prefix = (producer + '/NDNSF-DI/tensor/request/' + request_id.rsplit('/', 1)[1] +
                          '/attempt/1/round/0/phase/execute/role/' + role + '/step/role-execution/')
                step = re.fullmatch(re.escape(prefix) +
                                    f'layers/none/none/op/{operation}/rank/{i}/batch/0/'
                                    r'port/role-execution%2Fstep%2F(0|[1-9]\d*)/rep/[^/]+', name)
                require(step and envelope['requestId'] == request_id and envelope['role'] == role
                        and not envelope['segmentManifest'], 'gradient binding ' + name)
                version = int(step[1])
                require((operation, version) not in versions, 'repeated gradient publication')
                versions.add((operation, version))
                count = envelope['segments']
                inline = envelope['inlineFirstSegment']
                require(type(count) is int and count > 0 and type(inline) is bool and
                        envelope['publishedDataPackets'] == count + 1 - int(inline),
                        'gradient publication packet count')
                suffixes = ['/MANIFEST'] + ['/DATA/seg=' + str(j) for j in range(int(inline), count)]
                expected.update(name + suffix for suffix in suffixes)
                objects[name] = dict(owner=node, operation=operation, version=version, bucket=0,
                                     segments=count, inline=inline,
                                     packets=dict.fromkeys(suffixes))
        required = {(kind, step) for writer, kind in routes if writer == node
                    for step in range(steps)}
        require(versions == required, 'incomplete gradient publication cover ' + node)
    require(set(reads) == publications == set(objects), 'gradient names differ across receipts')
    digest = hashlib.sha256()
    with log.open('rb') as stream:
        def lines():
            for line in stream:
                digest.update(line)
                yield line.decode()
        events = gradient_events(lines(), peers, expected)
    require('sha256:' + digest.hexdigest() == trace['sha256'], 'router trace digest')
    totals = {}
    site_traffic = {}
    for name, obj in objects.items():
        readers = routes[obj['owner'], obj['operation']]
        require(sorted(reads[name]) == sorted(readers), 'gradient reader cover ' + name)
        if hierarchical:
            obj['readers'] = reads[name]
        owner = hop[obj['owner']]
        reader_faces = {hop[node] for node in readers} - {owner}
        site_event = None
        if sites:
            from_b = owner == 'router2'
            remote = sorted(node for node in reads[name] if (hop[node] == 'router2') != from_b)
            obj['remoteReaders'] = remote
            if not remote and from_b:
                # B-local UP/DOWN packets never traverse the monitored router.
                require(not any(name + suffix in events for suffix in obj['packets']),
                        'B-local gradient observed on router A ' + name)
                obj['packets'] = {}
                obj['observation'] = 'provider-receipts-only'
                continue
        if sites and remote:
            direction = 'router2/router' if from_b else 'router/router2'
            site_event = 'IncomingData' if from_b else 'OutgoingData'
            obj['siteDirection'] = direction
            traffic = site_traffic.setdefault(direction, dict(logicalReads=0, objects=0))
            traffic['logicalReads'] += len(remote)
            traffic['objects'] += 1
        for suffix in obj['packets']:
            packet = events.get(name + suffix, [])
            if sites and not site_event:
                require(all(peer != 'router2' for _, peer, _ in packet),
                        'A-local gradient on inter-site face ' + name + suffix)
            row = gradient_packet(packet, owner, reader_faces, site_event)
            obj['packets'][suffix] = row
            group = 'manifest' if suffix == '/MANIFEST' else 'segments'
            if site_event:
                require(row['complete'] and row['siteData'] > 0,
                        'incomplete inter-site gradient ' + name + suffix)
                counts = traffic.setdefault(group, dict(names=0, dataPackets=0))
                counts['names'] += 1
                counts['dataPackets'] += row['siteData']
            elif hierarchical:
                require(row['complete'], 'incomplete gradient ' + name + suffix)
            total = totals.setdefault(group, defaultdict(int))
            total['names'] += 1
            total['incomplete'] += not row['complete']
            total['distinctReaders'] += len(row['readers'])
            if row['complete']:
                total['netSaved'] += len(reader_faces) - row['arrivals']
                total['refetches'] += row['arrivals'] - row['redundant'] - 1
            for key in ('arrivals', 'upstream', 'retries', 'duplicates', 'redundant', 'discarded',
                        'repeated', 'hits', 'pitSaved', 'csSaved'):
                total[key] += row[key]
    require(trace['routerCs'] == 'on' or not any(t['hits'] for t in totals.values()),
            'CS hit with serving disabled')
    result = dict(request=request_id, faces=peers, publications=len(objects),
                  fetches=sum(map(len, reads.values())), totals=totals, objects=objects)
    if sites:
        result['siteTraffic'] = site_traffic
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--trace', action='store_true', help='check a diagnostic NFD debug trace')
    args = parser.parse_args()
    directory = args.directory
    record = {}
    def load(name):
        return json.loads((directory / (name + '.json')).read_text())
    if (directory / 'configuration.json').exists():
        config = load('configuration')
    elif (directory / 'result.json').exists():
        config = load('result')['deployment']
    else:
        record = load('record')
        config = training_config(record)
    before = load('forwarding-before')
    after = load('forwarding-after')
    result = check(config, before, after)
    if config.get('sites'):
        result['sites'] = config['sites']
        result['siteBytes'] = [r['siteBytes'] for r in record['phases']['rounds']]
    cs = cs_delta(config, before, after)
    if cs:
        result['cs'] = cs
    if any('fast_tensor_port' in node for node in config['nodes']):
        result['fast'] = verify_fast(directory, config, before, args.trace)
    elif args.trace and config.get('training') and record.get('gradientTrace'):
        result['gradients'] = verify_gradients(directory, config, before, record)
    elif args.trace:
        result['tensor'] = verify_tensor(directory, config, before)
    print(json.dumps(result))
