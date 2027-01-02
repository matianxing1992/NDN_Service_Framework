"""MiniNDN topology facilities for the shared installed native deployment owner.

No task, authorization, planning or inference decisions belong in this module.
Imports are lazy so host and Slurm installations do not require MiniNDN.
"""
from __future__ import annotations

import contextlib
from functools import partial
import hashlib
import heapq
import json
import os
from pathlib import Path
import re
import shutil
import signal
import stat
import subprocess
import sys
import threading
import time

from . import cluster
from .processes import owned_state, process_identity, stop_owned, write_json


@contextlib.contextmanager
def _bounded(deadline):
    """Bound synchronous topology-library operations on the CLI's main thread."""
    if threading.current_thread() is not threading.main_thread():
        raise cluster.ClusterError('MININDN_REQUIRES_MAIN_THREAD')
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise cluster.ClusterError('MININDN_FACILITY_TIMEOUT')

    def expired(signum, frame):
        raise cluster.ClusterError('MININDN_FACILITY_TIMEOUT')

    previous = signal.signal(signal.SIGALRM, expired)
    timer = signal.setitimer(signal.ITIMER_REAL, min(30, remaining))
    try:
        yield
    finally:
        signal.setitimer(signal.ITIMER_REAL, *timer)
        signal.signal(signal.SIGALRM, previous)


def egress_netem_arguments(row, rate, dev):
    """Return the tc argv for one directional egress row.

    Defaults keep the historical argument sequence unchanged. Optional jitter
    and loss are appended only when configured. tc's netem grammar takes the
    jitter as the positional second value after ``delay`` (``delay TIME
    JITTER``), not as a ``jitter`` keyword; ``loss PERCENT%`` is a separate
    option.
    """
    argv = ['tc', 'qdisc', 'replace', 'dev', dev, 'root', 'handle', '7:',
            'netem', 'limit', str(row['queue_packets']),
            'delay', str(row['delay_us']) + 'us']
    if 'jitter_us' in row:
        argv.append(str(row['jitter_us']) + 'us')
    argv += ['rate', str(rate) + 'mbit']
    if 'loss_percent' in row:
        loss = row['loss_percent']
        text = str(int(loss)) if float(loss).is_integer() else repr(float(loss))
        argv += ['loss', text + '%']
    return argv


class MiniNdnFacility:
    """Own one topology and its bound shells while cluster owns native roles."""

    def __init__(self, config, root, state, deadline):
        self.config, self.root, self.state, self.deadline = config, root, state, deadline
        self.network = None
        self.hosts = {}
        self.egress = []
        self.fast_nodes = {}
        self.switched = False
        self.children = []
        self.record = {'schema': 'ndnsf-di-minindn-facility-v1', 'status': 'STARTING',
                       'nodes': {}, 'launches': [], 'cleanup': [],
                       'hosts': [node['host'] for node in config['nodes']],
                       'creation_started': False}
        state['facility'] = self.record
        self._save()

    def _save(self):
        write_json(self.root / 'state.json', self.state)

    def _capture(self, row, child):
        deadline = min(self.deadline, time.monotonic() + 2)
        while True:
            try:
                proof = process_identity(child.pid)
                if (proof and proof.get('exe') == row['expected_exe'] and
                        proof.get('bindings') == row['bindings'] and owned_state(proof) == 'RUNNING'):
                    namespace = os.readlink('/proc/' + str(child.pid) + '/ns/net')
                    row.update(proof=proof, network_namespace=namespace)
                    self._save()
                    return
            except (OSError, ValueError, IndexError, UnicodeError):
                pass
            if child.poll() is not None or time.monotonic() >= deadline:
                raise cluster.ClusterError('MININDN_NAMESPACE_IDENTITY:' + row['id'])
            time.sleep(0.01)

    def start(self, guard):
        if os.getuid() != 0:
            raise cluster.ClusterError('MININDN_REQUIRES_ROOT')
        try:
            from mininet.node import Host
            from minindn.minindn import Minindn
        except ImportError as error:
            raise cluster.ClusterError('MININDN_FACILITY_UNAVAILABLE:' + str(error)) from error
        topology = Path(self.config['platform']['topology'])
        if 'sha256:' + hashlib.sha256(topology.read_bytes()).hexdigest() != self.config[
                'platform']['topology_sha256']:
            raise cluster.ClusterError('MININDN_TOPOLOGY_CHANGED')
        names = {node['host'] for node in self.config['nodes']}
        # MiniNDN link creation may replace an identically named interface.
        # Reject an existing topology before creating any local facility.
        for path in Path('/proc').iterdir():
            if not path.name.isdigit():
                continue
            try:
                arguments = (path / 'cmdline').read_bytes().split(b'\0')
            except FileNotFoundError:
                continue
            if any(('mininet:' + name).encode() in arguments for name in names):
                raise cluster.ClusterError('MININDN_HOST_ALREADY_ACTIVE')
        probe = subprocess.run(['ip', '-j', 'link', 'show'], capture_output=True,
                               stdin=subprocess.DEVNULL, check=True, timeout=5, text=True)
        for interface in json.loads(probe.stdout):
            if any(interface['ifname'].startswith(name + '-eth') for name in names):
                raise cluster.ClusterError('MININDN_INTERFACE_ALREADY_ACTIVE')
        work = self.root / 'minindn-work'
        cluster._private_directory(work)
        facility = self
        sockets = {node['host']: node['nfd']['socket'] for node in self.config['nodes']}

        class BoundHost(Host):
            def terminate(self):
                row = next((row for row, child in facility.children if child.pid == self.pid), None)
                if not row or not cluster._valid_intent(row, facility.state):
                    raise cluster.ClusterError('MININDN_NAMESPACE_CLOSE_IDENTITY')
                if owned_state(row.get('proof')) == 'RUNNING':
                    try:
                        self.write('exit\n')
                        self.shell.wait(timeout=1)
                    except (OSError, subprocess.TimeoutExpired):
                        pass
                result = stop_owned(row.get('proof'))
                row['termination'] = result
                facility._save()
                if result['status'] != 'ZERO':
                    raise cluster.ClusterError('MININDN_NAMESPACE_CLOSE_UNKNOWN')
                # Links have already been deleted by Mininet.stop(). The base
                # cleanup now sees an exited shell and cannot signal its PID.
                super().terminate()

            def _popen(self, command, **kwargs):
                if 'env' in kwargs or 'mininet:' + self.name not in command:
                    return super()._popen(command, **kwargs)
                actor = 'namespace.' + self.name
                home = work / self.name
                cluster._private_directory(home)
                env = cluster._environment(home, sockets[self.name], actor, facility.state)
                kwargs['env'] = env
                row = {'id': actor, 'expected_exe': str(Path(shutil.which('bash')).resolve()),
                       'bindings': {key: env[key] for key in (
                           'NDNSF_DEPLOYMENT_ACTOR_ID', 'NDNSF_DEPLOYMENT_BOOT_ID',
                           'NDNSF_DEPLOYMENT_CONFIG_SHA256')}}
                facility.record['launches'].append(row)
                facility._save()
                try:
                    child = super()._popen(command, **kwargs)
                except OSError:
                    row['spawn_failed'] = True
                    facility._save()
                    raise
                facility.children.append((row, child))
                facility._capture(row, child)
                return child

        guard()
        with _bounded(self.deadline):
            # ndn_minindn's processTopo falls back to sys.argv when no args are
            # given; the host CLI is invoked through -m, so sys.argv can be empty
            # and args[0] raises IndexError. Seed argv for the duration of the call.
            previous_argv = sys.argv
            sys.argv = [str(topology)]
            try:
                parsed, _ = Minindn.processTopo(str(topology))
            finally:
                sys.argv = previous_argv
            if parsed.switches():
                raise cluster.ClusterError('MININDN_POINT_TO_POINT_TOPOLOGY_REQUIRED')
            # The library has no argv parameter. Isolate its CLI parsing and
            # restore caller arguments even if construction is interrupted.
            previous = sys.argv
            try:
                sys.argv = [previous[0]]
                self.record['creation_started'] = True
                self._save()
                self.network = Minindn(topo=parsed, topoFile=str(topology), workDir=str(work),
                                       host=BoundHost, controller=None)
            finally:
                sys.argv = previous
            if self.network.ndnSecurityDisabled:
                raise cluster.ClusterError('MININDN_NATIVE_SECURITY_REQUIRED')
            self.hosts = {host.name: host for host in self.network.net.hosts}
            if set(self.hosts) != names:
                raise cluster.ClusterError('MININDN_TOPOLOGY_HOST_MISMATCH')
            self.network.start()
        for node in self.config['nodes']:
            host = self.hosts[node['host']]
            shell = next(row for row, child in self.children if child.pid == host.pid)
            self.record['nodes'][node['id']] = dict(host=node['host'], shell=shell['id'],
                                                   network_namespace=shell['network_namespace'])
        if len({row['network_namespace'] for row in self.record['nodes'].values()}) != len(names):
            raise cluster.ClusterError('MININDN_NAMESPACE_NOT_DISTINCT')
        mtu = self.config['platform'].get('mtu')
        if mtu is not None:
            for node in self.config['nodes']:
                for interface in self.hosts[node['host']].intfList():
                    if interface.link:
                        guard()
                        child, _ = self.management(node['id'], [
                            'ip', 'link', 'set', 'dev', interface.name, 'mtu', str(mtu)])
                        if child.returncode:
                            raise cluster.ClusterError('MININDN_SET_MTU:' + interface.name)
        self.record['status'] = 'STARTED'
        self._save()
        guard()

    def namespace(self, node_id):
        return self.record['nodes'][node_id]['network_namespace']

    def launcher(self, node_id):
        host = next(node['host'] for node in self.config['nodes'] if node['id'] == node_id)
        node = self.hosts[host]
        # Popen owns setsid(). MiniNDN's default mnexec -d would fork again
        # when that child is already a group leader, losing the native PID.
        return partial(node.popen, mncmd=['mnexec', '-a', str(node.pid)], start_new_session=True)

    def management(self, source, argv):
        node = next(n for n in self.config['nodes'] if n['id'] == source)
        child = self.launcher(source)(argv, env=cluster._environment(
            self.root / ('nfdc-' + source), node['nfd']['socket'], 'routes.' + source,
            self.state), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            output, _ = child.communicate(timeout=min(5, max(
                0.01, self.deadline - time.monotonic())))
        finally:
            if child.poll() is None:
                child.kill()
            child.wait()
        return child, output.decode('utf-8', errors='replace')

    def snapshot(self, directory, guard, phase):
        """Capture live paths and face counters outside the request timing interval."""
        snapshot = {}
        for node in self.config['nodes']:
            guard()
            source = node['id']
            host = self.hosts[node['host']]
            links = []
            for interface in host.intfList():
                link = interface.link
                if link:
                    peer = link.intf2 if link.intf1 is interface else link.intf1
                    link_row = dict(peer=peer.node.name, peer_ip=peer.IP(), ip=interface.IP(),
                                    delay=interface.params.get('delay'), bw=interface.params.get('bw'))
                    for kind in ('qdisc', 'class'):
                        child, link_row[kind] = self.management(
                            source, ['tc', '-s', kind, 'show', 'dev', interface.name])
                        if child.returncode:
                            raise cluster.ClusterError('MININDN_TC_READBACK:' + source)
                    if 'mtu' in self.config['platform']:
                        child, raw = self.management(source, [
                            'ip', '-j', 'link', 'show', 'dev', interface.name])
                        if child.returncode or json.loads(raw)[0]['mtu'] != self.config['platform']['mtu']:
                            raise cluster.ClusterError('MININDN_MTU_READBACK:' + interface.name)
                        link_row['mtu'] = self.config['platform']['mtu']
                    links.append(link_row)
            row = dict(host=node['host'], links=links, socket=node['nfd']['socket'])
            snapshot[source] = row
            if source in self.fast_nodes:
                child, log = self.fast_nodes[source]
                with log.open() as stream:
                    stream.seek(0, os.SEEK_END)
                    child.send_signal(signal.SIGUSR1)
                    with _bounded(self.deadline):
                        text = ''
                        while 'FASTNDN_END' not in text:
                            guard()
                            text += stream.read()
                            if child.poll() is not None:
                                raise cluster.ClusterError('FAST_NODE_STOPPED:' + source)
                            time.sleep(0.01)
                row['fast'] = text.split('FASTNDN_SNAPSHOT\n', 1)[1].split('FASTNDN_END', 1)[0]
                row['cs'] = next(line for line in row['fast'].splitlines() if line.startswith('cs '))
                continue
            for kind in ('face', 'fib', 'route', 'strategy', 'cs'):
                verb = 'info' if kind == 'cs' else 'list'
                child, row[kind] = self.management(source, ['nfdc', kind, verb])
                if child.returncode:
                    raise cluster.ClusterError('MININDN_READBACK_FAILED:' + source + ':' + kind)
        write_json(directory / ('forwarding-' + phase + '.json'), snapshot)

    def routes(self, directory, guard, spawn=None, children=None):
        # MiniNDN's routing helper launches unchecked shell commands on a thread
        # pool. Keep topology routing here as bounded, checked nfdc commands.
        nodes = {node['id']: node for node in self.config['nodes']}
        graph = {node_id: {} for node_id in nodes}
        ids = {node['host']: node['id'] for node in nodes.values()}
        for node_id, node in nodes.items():
            for interface in self.hosts[node['host']].intfList():
                if not interface.link:
                    continue
                link = interface.link
                other = link.intf2 if link.intf1 is interface else link.intf1
                # Link delay is the same weight used by MiniNDN's maintained
                # link-state helper. All commands use the destination's link IP.
                delay = float(str(interface.params.get('delay', '1ms')).replace('ms', ''))
                graph[node_id][ids[other.node.name]] = (delay, other.IP())
        for row in self.config['platform'].get('egress', []):
            host = self.hosts[row['from']]
            connections = host.connectionsTo(self.hosts[row['to']])
            if len(connections) != 1:
                raise cluster.ClusterError('MININDN_LINK_NOT_DIRECT')
            interface, peer = connections[0]
            if not peer.IP() or interface.node is not host:
                raise cluster.ClusterError('MININDN_LINK_INTERFACE_MISSING')
            self.egress.append((ids[host.name], interface.name, peer.IP(), row))
        origins = []
        for actor in self.config['actors']:
            if not actor['external']:
                origins.extend([(actor['node'], actor['identity']),
                                (actor['node'], actor['identity'] + '/KEY')])
            elif 'uplink' in self.config['platform'] or 'requester_edge' in self.config:
                edge = self.config['platform'].get('uplink') or self.config['requester_edge']
                origins.append((edge['node'], actor['identity']))
        origins.extend((route['to'], route['prefix']) for route in self.config['network']['routes'])
        origins.extend((node_id, self.config['network']['group']) for node_id in nodes)
        commands = []

        def apply(source, argv):
            guard()
            child, text = self.management(source, argv)
            commands.append(dict(source=source, arguments=argv, exit_code=child.returncode, output=text))
            write_json(directory / 'routes.json', {'commands': commands})
            if child.returncode:
                raise cluster.ClusterError('MININDN_ROUTE_FAILED:' + source)
            return text

        def create_face(source, address, port):
            uri = 'udp://' + address + ':' + str(port)
            text = apply(source, ['nfdc', 'face', 'create', uri, 'persistency', 'permanent'])
            match = re.search(r'face-(?:created|exists|updated) id=([0-9]+)', text)
            if not match:
                raise cluster.ClusterError('MININDN_FACE_ID_MISSING:' + source)
            return match.group(1)

        with _bounded(self.deadline):
            fast = self.config['platform'].get('forwarder') == 'fast'
            for source, node in nodes.items():
                faces = {}
                distances, queue = {}, [(0, source, '')]
                while queue:
                    cost, current, hop = heapq.heappop(queue)
                    if current in distances:
                        continue
                    distances[current] = (cost, hop)
                    for neighbor, (weight, address) in graph[current].items():
                        if neighbor not in distances:
                            heapq.heappush(queue, (cost + weight, neighbor,
                                                  address if current == source else hop))
                for destination, prefix in dict.fromkeys(origins):
                    if destination == source:
                        continue
                    if destination not in distances:
                        raise cluster.ClusterError('MININDN_ROUTE_UNREACHABLE:' + destination)
                    cost, address = distances[destination]
                    hop_node = next(neighbor for neighbor, (_, ip) in graph[source].items()
                                    if ip == address)
                    if any(source == owner and destination == ids[row['to']] and
                           hop_node != destination for owner, _, _, row in self.egress):
                        raise cluster.ClusterError('MININDN_SHAPED_ROUTE_NOT_DIRECT')
                    if fast:
                        faces.setdefault(hop_node, set()).add(prefix)
                        continue
                    if hop_node not in faces:
                        faces[hop_node] = create_face(source, address, nodes[hop_node]['nfd']['port'])
                    # A Producer below a multicast group must not inherit the group's
                    # other next hops at an intermediate router.
                    route = ['nfdc', 'route', 'add', prefix, faces[hop_node],
                             'cost', str(max(1, int(cost)))]
                    if prefix.startswith(self.config['network']['group'].rstrip('/') + '/'):
                        route.append('capture')
                    apply(source, route)
                if fast:
                    binary = Path(self.config['release']['prefix']) / 'bin/fast-ndn-forwarding'
                    socket = Path(node['nfd']['socket'])
                    socket.parent.mkdir(parents=True, exist_ok=True)
                    argv = [str(binary), '--node', str(socket), '--cs-max-packets',
                            str(node['nfd'].get('cs_max_packets', 0)), '--multicast',
                            self.config['network']['group']]
                    for neighbor, prefixes in faces.items():
                        local = graph[neighbor][source][1]
                        peer = graph[source][neighbor][1]
                        argv.extend(['--link', f"{local}:{node['nfd']['port']}",
                                     f"{peer}:{nodes[neighbor]['nfd']['port']}"])
                        for prefix in sorted(prefixes):
                            argv.extend(['--prefix', prefix])
                    name = 'nfd.' + source
                    home = self.root / ('nfd-' + source)
                    cluster._private_directory(home)
                    env = cluster._environment(home, str(socket), name, self.state)
                    child, row = spawn(name, 'nfd', argv, env, source)
                    children.append(({'id': name, 'kind': 'nfd'}, child, row))
                    log = Path(row['log'])
                    while 'FASTNDN_NODE_READY' not in log.read_text():
                        guard()
                        if child.poll() is not None:
                            raise cluster.ClusterError('FAST_NODE_START_FAILED:' + source)
                        time.sleep(0.01)
                    info = socket.lstat()
                    if not stat.S_ISSOCK(info.st_mode):
                        raise cluster.ClusterError('FAST_NODE_SOCKET_MISSING:' + source)
                    row['socket'] = dict(path=str(socket),
                                         identity=[info.st_dev, info.st_ino, info.st_mtime_ns])
                    self.fast_nodes[source] = (child, log)
                    self._save()

            for router, node in nodes.items():
                if 'fast_tensor_port' not in node:
                    continue
                # Capture only remote tensor prefixes. NFD retains the Producer's
                # local registration and the complete service control plane.
                port = node['fast_tensor_port']
                providers = {a['node']: a['identity'] + '/NDNSF-DI/tensor'
                             for a in self.config['actors'] if a['kind'] == 'provider'}
                binary = Path(self.config['release']['prefix']) / 'bin/fast-ndn-forwarding'
                argv = [str(binary)]
                for leaf, prefix in providers.items():
                    local = graph[leaf][router][1]
                    peer = graph[router][leaf][1]
                    argv.extend(['--udp-route', prefix, f'{local}:{port}',
                                 f"{peer}:{nodes[leaf]['nfd']['port']}"])
                name = 'fast.' + router
                env = cluster._environment(self.root / ('nfd-' + router), node['nfd']['socket'],
                                           name, self.state)
                child, row = spawn(name, 'fast-forwarder', argv, env, router)
                children.append(({'id': name, 'kind': 'fast-forwarder'}, child, row))
                while 'FASTNDN_UDP_READY' not in Path(row['log']).read_text():
                    guard()
                    time.sleep(0.01)
                for leaf in providers:
                    face = create_face(leaf, graph[leaf][router][1], port)
                    for other, prefix in providers.items():
                        if other != leaf:
                            apply(leaf, ['nfdc', 'route', 'add', prefix, face, 'capture'])
        guard()

    def accept_requester(self, directory, guard, spawn, children):
        """Expose the gateway NFD through one SSH stream-local forward."""
        from .node import _bind_requester_edge

        edge = self.config['requester_edge']
        gateway = edge['node']
        node = next(n for n in self.config['nodes'] if n['id'] == gateway)
        address, port = node['nfd']['address'], node['nfd']['port']
        endpoint = Path(edge['directory']) / 'edge.sock'
        relay = shutil.which('socat')
        if not relay or os.path.lexists(endpoint):
            raise cluster.ClusterError('MININDN_EDGE_SOCKET_UNAVAILABLE')
        env = cluster._environment(self.root / 'requester-edge', node['nfd']['socket'],
                                   'requester-edge', self.state)
        child, row = spawn('requester-edge', 'transport', [
            relay, f'UNIX-LISTEN:{endpoint},mode=0600,unlink-early=0,unlink-close=0',
            f'TCP4:{address}:{port},nodelay'], env, gateway)
        children.append(({'id': 'requester-edge', 'kind': 'transport'}, child, row))
        while not endpoint.exists():
            guard()
            time.sleep(0.025)
        info = endpoint.lstat()
        if not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.geteuid():
            raise cluster.ClusterError('MININDN_EDGE_SOCKET_INVALID')
        row['socket'] = dict(path=str(endpoint),
                             identity=[info.st_dev, info.st_ino, info.st_mtime_ns])
        self._save()
        # SSH runs as the invoking user, outside the gateway namespace.
        if os.geteuid() == 0 and 'SUDO_UID' in os.environ:
            os.chown(endpoint, int(os.environ['SUDO_UID']), -1, follow_symlinks=False)
        binding = dict(deployment_id=self.state['deployment_id'], boot_id=self.state['boot_id'],
                       configuration_sha256=self.state['configuration_sha256'],
                       release_sha256=cluster._digest_file(Path(self.config['release']['manifest'])))
        write_json(directory / 'requester-edge.json', dict(binding, address=address, port=port))

        def run(argv, *, allow_route_not_found=False):
            guard()
            process, output = self.management(gateway, ['nfdc', *argv])
            if process.returncode and not (allow_route_not_found and output.strip() == 'Route not found'):
                raise cluster.ClusterError('MININDN_EDGE_MANAGEMENT_FAILED:' + output[:256])
            return output

        observed = _bind_requester_edge(self.config, node, run, guard)
        return child, dict(binding, requester_edge=observed)

    def serve_requester(self, directory, guard, edge):
        """A clean relay EOF ends service. Only the Requester can attest inference."""
        child, receipt = edge
        seconds = self.config['service_window_seconds']
        until = time.monotonic() + seconds
        if until >= self.deadline:
            raise cluster.ClusterError('MININDN_WINDOW_EXCEEDS_DEADLINE')
        write_json(directory / 'service-window.json',
                   dict(receipt, ready_at=time.time(), seconds=seconds))
        while child.poll() is None:
            guard()
            if time.monotonic() >= until:
                raise cluster.ClusterError('MININDN_SERVICE_WINDOW_EXPIRED')
            time.sleep(0.1)
        if child.returncode:
            raise cluster.ClusterError('MININDN_EDGE_RELAY_FAILED')

    def connect_uplink(self, directory, guard, spawn, children):
        """Connect one isolated gateway to a job-bound host SSH stream."""
        from .node import _management_rows
        from .deployment_config import _name, _read_json

        uplink = self.config['platform']['uplink']
        peer = Path(uplink['directory'])
        gateway = uplink['node']
        port = uplink['port']
        relay = shutil.which('socat')
        if not relay:
            raise cluster.ClusterError('MININDN_UPLINK_RELAY_UNAVAILABLE')
        binding = {key: uplink[key] for key in ('configuration_sha256', 'release_sha256')}

        def wait_receipt(name):
            target = peer / name
            while not target.is_file():
                guard()
                cluster._check_running(children)
                time.sleep(0.1)
            row = _read_json(target)
            if any(row.get(k) != v for k, v in binding.items()):
                raise cluster.ClusterError('MININDN_UPLINK_BINDING_MISMATCH')
            return row

        edge = wait_receipt('requester-edge.json')
        if not isinstance(edge.get('boot_id'), str) or not edge['boot_id']:
            raise cluster.ClusterError('MININDN_UPLINK_BOOT_MISSING')
        binding['boot_id'] = edge['boot_id']
        if 'deployment_id' in uplink:
            if (edge.get('deployment_id') != uplink['deployment_id'] or 'job_id' in edge or
                    edge.get('address') != '127.0.0.1'):
                raise cluster.ClusterError('MININDN_UPLINK_PEER_MISMATCH')
            binding['deployment_id'] = uplink['deployment_id']
        elif not edge.get('job_id'):
            raise cluster.ClusterError('MININDN_UPLINK_JOB_MISSING')
        else:
            binding['job_id'] = edge['job_id']
        endpoint = peer / 'forward.sock'
        if not stat.S_ISSOCK(endpoint.lstat().st_mode):
            raise cluster.ClusterError('MININDN_UPLINK_SOCKET_INVALID')
        node = next(n for n in self.config['nodes'] if n['id'] == gateway)
        env = cluster._environment(self.root / 'uplink', node['nfd']['socket'], 'uplink', self.state)
        child, row = spawn('uplink', 'transport', [
            relay, 'TCP4-LISTEN:%d,bind=127.0.0.1,nodelay' % port,
            'UNIX-CONNECT:' + str(endpoint)], env, gateway)
        children.append(({'id': 'uplink', 'kind': 'transport'}, child, row))
        # Check the listening socket without consuming the single connection.
        while True:
            guard()
            cluster._check_running(children)
            with open('/proc/%s/net/tcp' % child.pid) as sockets:
                if any(line.split()[1:2] == ['0100007F:%04X' % port] and line.split()[3] == '0A'
                       for line in list(sockets)[1:]):
                    break
            time.sleep(0.025)

        def run(*args):
            guard()
            process, output = self.management(gateway, ['nfdc', *args])
            if process.returncode:
                raise cluster.ClusterError('MININDN_UPLINK_MANAGEMENT_FAILED:' + output[:256])
            return output

        uri = 'tcp4://127.0.0.1:%d' % port
        run('face', 'create', uri)
        faces = [item['faceid'] for item in _management_rows(run('face', 'list'))
                 if item.get('remote') == uri and item.get('faceid', '').isdigit()]
        if len(faces) != 1:
            raise cluster.ClusterError('MININDN_UPLINK_FACE_MISSING')
        group = self.config['network']['group']
        remote = [a['identity'] for a in self.config['actors'] if a['external']]
        for prefix in [group, *remote]:
            run('route', 'add', prefix, faces[0])
        pending = {_name(p, 'uplink.prefix') for p in [group, *remote]}
        for _ in range(20):
            for item in _management_rows(run('route', 'list')):
                if 'prefix' in item and item.get('nexthop') == faces[0]:
                    pending.discard(_name(item['prefix'], 'uplink.route'))
            if not pending:
                break
            time.sleep(0.1)
        if pending:
            raise cluster.ClusterError('MININDN_UPLINK_ROUTE_MISSING')
        window = wait_receipt('service-window.json')
        observed = window['requester_edge']
        local = {a['identity'] for a in self.config['actors'] if not a['external']}
        if (observed['local'] != 'tcp4://%s:%s' % (edge['address'], edge['port']) or
                set(observed['prefixes']) != local | {group} or
                ('deployment_id' in uplink and
                 not re.fullmatch(r'tcp4://127[.]0[.]0[.]1:[0-9]+', observed.get('remote', ''))) or
                window['ready_at'] + window['seconds'] <= time.time()):
            raise cluster.ClusterError('MININDN_UPLINK_WINDOW_MISMATCH')
        write_json(directory / 'uplink.json', dict(edge=edge, window=window, face=faces[0],
                                                    prefixes=remote, uri=uri))

    def shape(self, directory, guard, phase):
        """Only touch interfaces of this deployment's verified network namespaces."""
        records = []
        for source, dev, remote, row in self.egress:
            def run(*argv):
                guard()
                child = self.launcher(source)(
                    list(argv), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE, env={'PATH': '/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin',
                                                 'LC_ALL': 'C'})
                try:
                    out, err = child.communicate(timeout=min(
                        3, max(0.01, self.deadline - time.monotonic())))
                finally:
                    if child.poll() is None:
                        child.kill()
                    child.wait()
                if child.returncode:
                    raise cluster.ClusterError('MININDN_SHAPING_FAILED:' + source + ':' +
                                               err.decode(errors='replace')[:200])
                return out

            route, = json.loads(run('ip', '-j', 'route', 'get', remote))
            if route['dev'] != dev:
                raise cluster.ClusterError('MININDN_EGRESS_ROUTE_MISMATCH:' + source)
            rate = row['next_mbps'] if phase == 'switch' and 'next_mbps' in row else row['mbps']
            if phase == 'initial' or (phase == 'switch' and 'next_mbps' in row):
                run(*egress_netem_arguments(row, rate, dev))
            qdiscs = json.loads(run('tc', '-j', '-s', 'qdisc', 'show', 'dev', dev))
            if not any(q.get('kind') == 'netem' and q.get('handle') == '7:' and
                       q.get('root') is True for q in qdiscs):
                raise cluster.ClusterError('MININDN_EGRESS_QDISC_MISMATCH:' + source)
            records.append(dict(source=source, dev=dev, peer=remote, route=route,
                                target=row, qdiscs=qdiscs, observed_ns=time.monotonic_ns()))
        if records:
            write_json(directory / ('egress-' + phase + '.json'), {'interfaces': records})

    def switch_if_ready(self, directory, guard, barrier):
        if self.switched or not Path(barrier['ready_file']).is_file():
            return
        self.shape(directory, guard, 'before-switch')
        self.shape(directory, guard, 'switch')
        with Path(barrier['release_file']).open('x') as output:
            output.write('continue\n')
        self.switched = True

    def capture_failure(self, directory):
        """Read final counters before teardown without replacing the first failure."""
        if self.record['status'] != 'STARTED':
            return
        # A failed child or expired deployment also trips the normal run guard.
        # Use a shared closeout budget and only read the original live namespaces.
        original = self.deadline
        self.deadline = time.monotonic() + 3

        def guard():
            if time.monotonic() >= self.deadline:
                raise cluster.ClusterError('MININDN_COUNTER_TIMEOUT')

        try:
            for name, start, end, read in (('egress', 'initial', 'final', self.shape),
                                           ('forwarding', 'before', 'after', self.snapshot)):
                try:
                    if (not (directory / f'{name}-{start}.json').is_file() or
                            (directory / f'{name}-{end}.json').exists()):
                        continue
                    if any(child.poll() is not None for _, child in self.children):
                        raise cluster.ClusterError('MININDN_SHELL_EXITED')
                    guard()
                    read(directory, guard, end)
                except Exception as error:
                    self.record.setdefault('counter_errors', {})[name] = type(error).__name__
        finally:
            self.deadline = original

    def close(self):
        return close_facility(self.state, self.root, self.network, self.children)


def close_facility(state, root, network=None, children=()):
    """Close only persisted bound shell groups; no global MiniNDN cleanup."""
    record = state.get('facility')
    if not record:
        return True
    previously_closed = (record.get('status') == 'STOPPED' and not record.get('failure') and
                         record.get('namespace_survivors') == [] and record.get('remaining_interfaces') == [])
    previous = {row['id']: row for row in record.get('cleanup', [])}
    error = None
    if network is not None and not previously_closed:
        try:
            # Link deletion needs live namespace shells. BoundHost.terminate
            # closes each shell only after those link operations have drained.
            with _bounded(time.monotonic() + 15):
                network.stop()
        except BaseException as failure:
            error = str(failure) or type(failure).__name__
    cleanup = []
    for row in reversed(record['launches']):
        if not cluster._valid_intent(row, state):
            result = {'status': 'UNKNOWN', 'error': 'namespace launch binding mismatch'}
        else:
            cluster._recover(row)
            result = ({'status': 'ZERO'} if row.get('spawn_failed') and not row.get('proof')
                      else stop_owned(row.get('proof')))
        if previous.get(row['id'], {}).get('forced'):
            result['forced'] = True
        if row.get('termination', {}).get('forced'):
            result['forced'] = True
        for key in ('exitCode', 'reaped'):
            if key not in result:
                if key in row.get('termination', {}):
                    result[key] = row['termination'][key]
                elif key in previous.get(row['id'], {}):
                    result[key] = previous[row['id']][key]
        cleanup.append(dict(result, id=row['id']))
        record['cleanup'] = cleanup
        write_json(root / 'state.json', state)
    for _, child in children:
        child.poll()
    if previously_closed and not error and all(row['status'] == 'ZERO' for row in cleanup):
        # Kernel namespace inode numbers and interface names may be reused by
        # a later independent topology. Recheck owned groups, not that new
        # topology, when this facility already has a complete closeout proof.
        write_json(root / 'state.json', state)
        return True
    try:
        namespaces = {row.get('network_namespace') for row in record['launches']}
        namespaces.discard(None)
        survivors = []
        for path in Path('/proc').iterdir() if namespaces else ():
            if not path.name.isdigit():
                continue
            try:
                if os.readlink(path / 'ns/net') in namespaces:
                    survivors.append(int(path.name))
            except FileNotFoundError:
                continue
        interfaces = [path.name for path in Path('/sys/class/net').iterdir()
                      if any(path.name.startswith(name + '-eth') for name in record['hosts'])]
        record['namespace_survivors'] = survivors
        record['remaining_interfaces'] = interfaces
        if survivors or interfaces:
            error = error or 'MININDN_FACILITY_SURVIVORS'
    except OSError as failure:
        error = str(failure)
    record['failure'] = error
    closed = (not error and all(row['status'] == 'ZERO' for row in cleanup))
    record['status'] = 'STOPPED' if closed else 'UNKNOWN'
    write_json(root / 'state.json', state)
    return closed
