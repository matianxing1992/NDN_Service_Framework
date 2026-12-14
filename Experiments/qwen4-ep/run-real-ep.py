"""Drive the native sparse EP transport probe through two owned UDP-linked NFDs.

Prerequisites this script does NOT provide:

  * root privileges (it creates network namespaces and veth pairs);
  * the built probe (./waf build --targets=exact-tensor-transport) and every
    runtime library it links, passed with --library-dir (the probe needs
    libggml.so.1 from the installed llama SDK);
  * a candidate configuration from Experiments/qwen4-ep/make-ep-config.py;
  * a benchmark driver that speaks the Strata serve protocol
    (Experiments/qwen4-ep/benchmark.py).
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import socket
import struct
import tempfile
import time
import uuid

import shutil
TCPDUMP = shutil.which('tcpdump') or '/usr/sbin/tcpdump'

parser = argparse.ArgumentParser()
parser.add_argument('output', type=Path)
parser.add_argument('--probe', type=Path)
parser.add_argument('--trace', action='store_true')
mode = parser.add_mutually_exclusive_group()
mode.add_argument('--manifest', action='store_true')
mode.add_argument('--bounded', action='store_true')
parser.add_argument('--kernel', type=Path)
parser.add_argument('--paced-mbit', type=int, choices=(200, 500, 1000))
parser.add_argument('--rows', type=int, choices=range(1, 33), default=1)
parser.add_argument('--rounds', type=int, choices=range(1, 33), default=16)
parser.add_argument('--library-dir', action='append', type=Path, default=[])
parser.add_argument('--ping-bin', type=Path)
parser.add_argument('--benchmark', type=Path, required=True)
parser.add_argument('--config', type=Path, required=True)
parser.add_argument('--expert-layer', type=int, default=18)
parser.add_argument('--remote-slots', type=int, default=64)
parser.add_argument('--mtu', type=int, choices=(1500, 9000), required=True)
parser.add_argument('--benchmark-rounds', type=int, choices=range(1, 5), default=1)
args = parser.parse_args()
if os.geteuid():
    raise SystemExit('private veth network namespaces need root')
prefix = 'ep' + uuid.uuid4().hex[:8]
names = [prefix + suffix for suffix in ('a', 'b')]
interfaces = [prefix + suffix for suffix in ('0', '1')]
addresses = ['192.0.2.1', '192.0.2.2']
output = args.output.resolve()
output.mkdir(mode=0o755)
processes = []
owned_namespaces = []
owned_veth = False
receipt = {'namespaces': names, 'pids': [], 'cleanups': [], 'probeExit': None, 'mtu': args.mtu}

def run(argv, **kwargs):
    return subprocess.run(argv, check=True, timeout=8, text=True, **kwargs)

def ip(*argv):
    return run(['ip', *argv], stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout

def local_nfd_env(directory):
    return dict(os.environ, HOME=str(directory), NDN_CLIENT_TRANSPORT='unix://' + str(directory/'nfd.sock'),
                NDN_CLIENT_PIB='pib-sqlite3:' + str(directory/'pib'),
                NDN_CLIENT_TPM='tpm-file:' + str(directory/'tpm'))

def nfdc(directory, *argv):
    return run(['/usr/local/bin/nfdc', *argv], env=local_nfd_env(directory),
               stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout

with tempfile.TemporaryDirectory(dir='/tmp', prefix='ep-nfd-') as scratch:
    work = Path(scratch)
    try:
        for name in names:
            ip('netns', 'add', name)
            owned_namespaces.append(name)
        ip('link', 'add', interfaces[0], 'type', 'veth', 'peer', 'name', interfaces[1])
        owned_veth = True
        for name, link, addr in zip(names, interfaces, addresses):
            ip('link', 'set', link, 'netns', name)
            ip('-n', name, 'link', 'set', 'lo', 'up')
            ip('-n', name, 'addr', 'add', addr + '/30', 'dev', link)
            ip('-n', name, 'link', 'set', link, 'mtu', str(args.mtu))
            ip('-n', name, 'link', 'set', link, 'up')
        if args.paced_mbit:
            # Scope the comparison to this trial's owned remote veth only.
            paced_command = ['/usr/sbin/tc', 'qdisc', 'add', 'dev', interfaces[1],
                             'root', 'tbf', 'rate', str(args.paced_mbit) + 'mbit',
                             'burst', '16384', 'limit', '1048576']
            ip('netns', 'exec', names[1], *paced_command)
            receipt['pacedCommand'] = paced_command
        nodes = [work/'a', work/'b']
        for name, directory in zip(names, nodes):
            directory.mkdir(mode=0o700)
            config = directory/'nfd.conf'
            config.write_text(
                f'general {{}}\nlog {{ default_level NONE }}\n'
                f'tables {{ cs_max_packets 0 }}\n'
                f'face_system {{ unix {{ path "{directory / "nfd.sock"}" }} '
                f'tcp {{ listen no }} udp {{ listen yes port 6363 mcast no }} }}\n'
                'authorizations { authorize {\ncertfile any\nprivileges {\nfaces\nfib\n'
                'strategy-choice\ncs\n}\n} }\nrib { localhost_security { trust-anchor { type any } } }\n'
            )
            with (output/(name+'.log')).open('w') as log:
                process = subprocess.Popen(['ip', 'netns', 'exec', name, '/usr/local/bin/nfd',
                                            '--config', str(config)],
                                           env=local_nfd_env(directory), stdout=log, stderr=log)
            processes.append(process)
            receipt['pids'].append(process.pid)
            deadline = time.monotonic() + 5
            while not (directory/'nfd.sock').is_socket():
                if process.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError(f'{name} failed to open its Unix socket')
                time.sleep(0.025)
            receipt.setdefault('networkNamespaces', []).append(
                os.readlink(f'/proc/{process.pid}/ns/net'))
        if len(set(receipt['networkNamespaces'] + [os.readlink('/proc/self/ns/net')])) != 3:
            raise RuntimeError('endpoints must have distinct private network namespaces')
        def udp_counters(index, phase):
            uri = 'udp4://' + addresses[1-index] + ':6363'
            listing = nfdc(nodes[index], 'face', 'list')
            (output/f'face-{index}-{phase}.txt').write_text(listing)
            line, = (line for line in listing.splitlines() if 'remote=' + uri + ' ' in line)
            counters = re.search(r'in=\{(\d+)i (\d+)d .*?out=\{(\d+)i (\d+)d ', line)
            if counters is None:
                raise RuntimeError(f'could not read the counters for {uri}')
            return tuple(int(count) for count in counters.groups())
        for index, directory in enumerate(nodes):
            uri = 'udp4://' + addresses[1-index] + ':6363'
            nfdc(directory, 'face', 'create', uri)
            nfdc(directory, 'route', 'add', '/test/provider/spec170', uri)
            (output/f'route-{index}.txt').write_text(nfdc(directory, 'route', 'list'))
        def snapshot_network(label):
            for index, name in enumerate(names):
                for file in ('snmp', 'netstat', 'sockstat', 'udp'):
                    contents = ip('netns', 'exec', name, 'cat', '/proc/net/' + file)
                    (output/f'{label}-{index}-{file}.txt').write_text(contents)
                if args.paced_mbit:
                    tc = ip('netns', 'exec', name, '/usr/sbin/tc', '-s', '-j',
                            'qdisc', 'show', 'dev', interfaces[index])
                    (output/f'{label}-{index}-qdisc.json').write_text(tc)
                links = ip('-n', name, '-s', '-j', 'link', 'show', 'dev', interfaces[index])
                (output/f'{label}-{index}-link.json').write_text(links)

        before = [udp_counters(index, 'before') for index in range(2)]
        if args.ping_bin is not None:
            count = 200
            for size in (64, 4096, 8192):
                for side in (0, 1):
                    peer = 1 - side
                    name = f'/test/provider/spec170/ping/{size}/{side}'
                    tag = f'ping-{size}-{side}'
                    with (output/(tag+'-server.log')).open('w') as log:
                        server = subprocess.Popen(
                            [str(args.ping_bin/'ndnpingserver'), '-q', '-p', str(count),
                             '-s', str(size), name],
                            env=local_nfd_env(nodes[peer]), stdout=log, stderr=log)
                        processes.append(server)
                        time.sleep(0.2)
                        with (output/(tag+'.log')).open('w') as client_log:
                            run([str(args.ping_bin/'ndnping'), '-i', '5', '-o', '300',
                                 '-c', str(count), name],
                                env=local_nfd_env(nodes[side]), stdout=client_log,
                                stderr=client_log)
                        if server.wait(timeout=3) != 0:
                            raise RuntimeError(f'{tag} producer did not finish')
        if args.probe is not None:
            if args.ping_bin is not None:
                raise RuntimeError('probe traffic must be isolated from ping calibration')
            capture = output/'peer-udp.pcap'
            with (output/'tcpdump.log').open('w') as log:
                observer = subprocess.Popen(
                    ['ip', 'netns', 'exec', names[0], TCPDUMP, '-i', interfaces[0],
                     '-n', '-s', '0', '--immediate-mode', '-U', '-w', str(capture), 'udp port 6363'],
                    stdout=log, stderr=log)
            processes.append(observer)
            deadline = time.monotonic() + 3
            while not capture.exists() or capture.stat().st_size < 24:
                if observer.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError('private UDP observer did not start')
                time.sleep(0.02)
            env = dict(os.environ,
                       NDNSF_MOE_PROBE_ROUNDS=str(args.rounds),
                       NDNSF_MOE_PROBE_ROWS=str(args.rows),
                       NDNSF_MOE_PROBE_MANIFEST=('bounded' if args.bounded else
                                                '1' if args.manifest else '0'),
                       NDNSF_MOE_PROBE_MAIN_SOCKET=str(nodes[0]/'nfd.sock'),
                       NDNSF_MOE_PROBE_REMOTE_SOCKET=str(nodes[1]/'nfd.sock'))
            env.pop('NDNSF_MOE_PROBE_KERNEL', None)
            if args.kernel is not None:
                env['NDNSF_MOE_PROBE_KERNEL'] = str(args.kernel.resolve(strict=True))
                receipt['kernel'] = env['NDNSF_MOE_PROBE_KERNEL']
            if args.trace:
                env['NDN_LOG'] = ('ndnsf.di.RuntimeEvidence=WARN:'
                                  'ndn_service_framework.ServiceProvider=WARN')
                env['NDNSF_CONTROL_TIMING'] = '1' 
                env['NDNSF_DI_RUNTIME_TIMING'] = '1'
                env['NDNSF_COLLAB_LARGE_FETCH_TIMING'] = '1'
            if args.library_dir:
                env['LD_LIBRARY_PATH'] = ':'.join(str(path.resolve(strict=True))
                                                   for path in args.library_dir)
            closure = run(['ldd', str(args.probe.resolve())], env=env, stdout=subprocess.PIPE).stdout
            (output/'probe-ldd.txt').write_text(closure)
            if 'not found' in closure:
                raise RuntimeError('native probe has missing runtime libraries')
            snapshot_network('before')
            main_app, main_transport = socket.socketpair()
            remote_app, remote_transport = socket.socketpair()
            sockets = (main_app, main_transport, remote_app, remote_transport)
            for link in sockets:
                for opt in (socket.SO_RCVTIMEO, socket.SO_SNDTIMEO):
                    link.setsockopt(socket.SOL_SOCKET, opt, struct.pack("ll", 240, 0))
            relay_env = dict(env, NDNSF_MOE_PROBE_EP_MAIN_FD=str(main_transport.fileno()),
                             NDNSF_MOE_PROBE_EP_REMOTE_FD=str(remote_transport.fileno()),
                             NDNSF_MOE_PROBE_ROUNDS="1")
            try:
                with (output/'probe.log').open('w') as log:
                    probe = subprocess.Popen([str(args.probe.resolve()), '--log_level=message',
                        '--run_test=Spec282SparseExpertTransport/SparseMoeDispatchAndReturnReuseProtectedExactTransport'],
                        env=relay_env, stdout=log, stderr=log,
                        pass_fds=(main_transport.fileno(), remote_transport.fileno()))
                processes.append(probe)
                main_transport.close()
                remote_transport.close()
                with (output/'benchmark-driver.log').open('w') as log:
                    benchmark = subprocess.Popen(
                        ["/usr/bin/python3", str(args.benchmark.resolve()), str(args.config.resolve()),
                         str(output / "benchmark"), "--rounds", str(args.benchmark_rounds), "--layer",
                         str(args.expert_layer), "--remote-slots", str(args.remote_slots),
                         "--relay-fds", str(main_app.fileno()), str(remote_app.fileno())],
                        pass_fds=(main_app.fileno(), remote_app.fileno()), stdout=log, stderr=log)
                processes.append(benchmark)
                main_app.close()
                remote_app.close()
                receipt["benchmarkExit"] = benchmark.wait(timeout=745)
                receipt["probeExit"] = probe.wait(timeout=15)
            finally:
                for link in sockets:
                    link.close()
            receipt['rounds'] = args.rounds
            receipt['rows'] = args.rows
            receipt['manifest'] = args.manifest or args.bounded
            receipt['manifestBounded'] = args.bounded
            receipt['pacedMbit'] = args.paced_mbit
            snapshot_network('after')
            observer.terminate()
            if observer.wait(timeout=5):
                raise RuntimeError('private UDP observer did not exit normally')
            packets = run([TCPDUMP, '-nn', '-r', str(capture)],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout
            (output/'peer-udp.txt').write_text(packets)
            receipt['capturedUdpPacketsByDirection'] = [
                packets.count(f'{addresses[index]}.6363 > {addresses[1-index]}.6363')
                for index in range(2)]
            if receipt["probeExit"]:
                raise RuntimeError(f'probe exited {receipt["probeExit"]}')
            wire_counts = re.findall(
                r'relay (dispatch|return) (\d+) exact Interests=(\d+), exact Data=(\d+), '
                r'exact Data wire bytes=(\d+)', (output/'probe.log').read_text())
            if not wire_counts or len(wire_counts) % 2:
                raise RuntimeError('real decode performed no complete NDN expert exchange')
            expected_order = [(direction, r) for r in range(len(wire_counts) // 2)
                              for direction in ('dispatch', 'return')]
            receipt['decodeExchanges'] = len(wire_counts) // 2
            if [(direction, int(r)) for direction, r, *_ in wire_counts] != expected_order:
                raise RuntimeError('missing per-round native wire observations')
            counts = [(direction, int(r), int(i), int(d), int(w))
                      for direction, r, i, d, w in wire_counts]
            receipt['observedExactCounts'] = [
                dict(direction=direction, round=r, interests=i, data=d, dataWireBytes=w)
                for direction, r, i, d, w in counts]
            for i in (0, 1):
                expect = sum((d if direction == 'dispatch' else interests) if i == 0
                             else (interests if direction == 'dispatch' else d)
                             for direction, _, interests, d, _ in counts)
                if receipt['capturedUdpPacketsByDirection'][i] != expect:
                    raise RuntimeError(f'NFD wire capture direction {i} did not cover all '
                                       f'{expect} observed exact Interest and Data packets')
        after = [udp_counters(index, 'after') for index in range(2)]
        deltas = [tuple(end - start for start, end in zip(before[index], after[index]))
                  for index in range(2)]
        receipt['udpFaceInterestDataDeltas'] = [dict(zip(
            ('interestsIn', 'dataIn', 'interestsOut', 'dataOut'), row)) for row in deltas]
        if receipt.get("benchmarkExit") != 0:
            raise RuntimeError("real EP token verification failed")
        receipt['setup'] = 'pass'
    finally:
        for process in processes:
            if process.poll() is None:
                process.terminate()
        for process in processes:
            try:
                status = process.wait(timeout=5)
                receipt['cleanups'].append({'pid': process.pid, 'exit': status, 'forced': False})
            except subprocess.TimeoutExpired:
                process.kill()
                receipt['cleanups'].append({'pid': process.pid, 'exit': process.wait(timeout=3),
                                            'forced': True})
        try:
            for namespace in reversed(owned_namespaces):
                ip('netns', 'del', namespace)
        finally:
            if owned_veth:
                host_links = {row['ifname'] for row in json.loads(ip('-j', 'link', 'show'))}
                for interface in interfaces:
                    if interface in host_links:
                        ip('link', 'del', interface)
                        break
            receipt['survivingNamespaces'] = [n for n in names if n in ip('netns', 'list').split()]
            host_links = {row['ifname'] for row in json.loads(ip('-j', 'link', 'show'))}
            receipt['remainingInterfaces'] = sorted(set(interfaces) & host_links)
            (output/'result.json').write_text(json.dumps(receipt, indent=2) + '\n')
    if (receipt['survivingNamespaces'] or receipt['remainingInterfaces'] or
            any(row['exit'] or row['forced'] for row in receipt['cleanups'])):
        raise RuntimeError('private NFD cleanup was not clean')
