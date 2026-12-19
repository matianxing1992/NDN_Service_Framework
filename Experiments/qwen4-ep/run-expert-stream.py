"""Run cold and optional warm pinned EP requests through installed C++ actors."""

import argparse
import csv
import hashlib
from itertools import takewhile
import json
import os
from pathlib import Path
import re
import secrets
import signal
import subprocess
import sys
import tempfile
import time

from expert_coverage import (ExchangeTiming, coverage_receipt, timing_summary,
                             transfer_timing_receipt)

HERE = Path(__file__).resolve().parent
FIXTURES = HERE.parents[1] / 'tests/minindn'
POLICY = HERE / 'expert-stream.policies'
BINDIR = Path('/usr/local/bin')
ACTOR = BINDIR / 'di-expert-stream-actor'
CONTROLLER = BINDIR / 'App_ServiceController'
stop_signal = None


def interrupted(signum, frame):
    # Defer until a just-started process has been registered for cleanup.
    global stop_signal
    stop_signal = signum


def check_interrupted():
    if stop_signal is not None:
        raise InterruptedError(f'EP launcher interrupted by signal {stop_signal}')


def group_alive(pid):
    try:
        os.killpg(pid, 0)
        return True
    except ProcessLookupError:
        return False


def reap(name, child, receipt):
    if (name in ('controller', 'nfd', 'fast') or name.startswith('nfd.')) and child.poll() is None:
        child.terminate()
    try:
        child.wait(timeout=15)
    except subprocess.TimeoutExpired:
        pass
    if group_alive(child.pid):
        receipt['forced'].append(name)
        for sig in (signal.SIGTERM, signal.SIGKILL):
            try:
                os.killpg(child.pid, sig)
            except ProcessLookupError:
                break
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                child.poll()
                if not group_alive(child.pid):
                    break
                time.sleep(0.1)
            if not group_alive(child.pid):
                break
    receipt['exits'][name] = child.poll()
    if group_alive(child.pid):
        receipt['remainingGroups'].append(child.pid)


ROLE_DONE = re.compile(
    r'^EP_ROLE_DONE role=(\w+) round=(\d+) backend=(\d+) '
    r'request=(\S+) prompt=(\d+) decode=(\d+)$')


def parse_cpu_mask(mask, allowed):
    selected = set()
    for entry in mask.split(','):
        match = re.fullmatch(r'([0-9]+)(?:-([0-9]+))?', entry)
        if not match:
            raise ValueError(f'invalid CPU-list entry {entry!r}')
        start = int(match[1])
        end = int(match[2]) if match[2] is not None else start
        if start > end:
            raise ValueError(f'reversed CPU range {entry!r}')
        members = {cpu for cpu in allowed if start <= cpu <= end}
        if len(members) != end - start + 1:
            raise ValueError(f'CPU range {entry!r} outside allowed CPUs {sorted(allowed)}')
        if selected & members:
            raise ValueError(f'overlapping CPU-list entry {entry!r}')
        selected.update(members)
    return selected


def role_log(log):
    for line in log:
        # The diagnostic logger and the actor may share one output descriptor.
        marker = line.find('EP_ROLE_DONE ')
        if marker < 0:
            marker = line.find('EP_GATHER ')
        if marker > 0:
            yield line[:marker] + '\n'
            yield line[marker:]
        else:
            yield line


def check_roles(output, receipt):
    logs = {}
    traffic = {}
    instances = {}
    requests = {}
    boundaries = {}
    for role in ('main', 'remote'):
        lines = []
        records = []
        boundaries[role] = []
        prompt_marker = 'NDNSF_EP_PROMPT ' if role == 'main' else 'NDNSF_EP_PROMPT_PEER '
        prompt_records = 0
        with (output / (role + '.log')).open(errors='replace') as log:
            for line in role_log(log):
                if line.startswith(('NDNSF_EP_', 'EP_TRAFFIC ', 'EP_TOKEN_TIMES ', 'EP_GATHER ')):
                    lines.append(line)
                if line.startswith(prompt_marker):
                    prompt_records += 1
                if line.startswith('EP_ROLE_DONE '):
                    match = ROLE_DONE.match(line)
                    if not match or match[1] != role:
                        return False
                    boundaries[role].append(prompt_records)
                    records.append(match.groups()[1:])
        logs[role] = ''.join(lines)
        if [int(record[0]) for record in records] != list(range(1, receipt['rounds'] + 1)):
            return False
        ids = {int(record[1]) for record in records}
        if len(ids) != 1 or 0 in ids:
            return False
        instances[role] = ids.pop()
        requests[role] = [dict(requestId=request_id, promptBlocks=int(prompt),
                               decodeBlocks=int(decode))
                          for _, _, request_id, prompt, decode in records]
        records = re.findall(r'EP_TRAFFIC roots=(\d+) data=(\d+) dataBytes=(\d+) '
                             r'interests=(\d+) interestBytes=(\d+)', logs[role])
        if len(records) != 1:
            return False
        traffic[role] = dict(zip(('roots', 'data', 'dataBytes', 'interests', 'interestBytes'),
                                 map(int, records[0])))
        if receipt.get('fastForwarder'):
            counts = re.findall(r'EP_TRAFFIC .* fastFrames=(\d+)', logs[role])
            if counts != [str(traffic[role]['data'] + traffic[role]['interests'])]:
                return False
            traffic[role]['fastFrames'] = int(counts[0])
    receipt['traffic'] = traffic
    rounds = receipt['rounds']
    if requests['main'] != requests['remote']:
        return False
    if receipt.get('protocolFixture'):
        receipt['backendInstances'] = instances
        rows = requests['main']
        return (len({row['requestId'] for row in rows}) == 2 and
                all(row['promptBlocks'] == row['decodeBlocks'] == 1 for row in rows) and
                all(counts['dataBytes'] and counts['interestBytes'] and counts['roots']
                    for counts in traffic.values()) and
                record_tokens(output, receipt, logs['main'], rows))
    completed = sum(item['promptBlocks'] + item['decodeBlocks'] for item in requests['main'])
    gather = receipt.get('dualTrunk', False)
    receipt.update(coverage_receipt(
        logs['main'], logs['remote'], completed, inputs=receipt['inputs'],
        outputs=receipt['outputs'], rounds=rounds, gather=gather,
        prompt_boundaries=list(zip(boundaries['main'], boundaries['remote']))))
    expected_dispatch_roots = (receipt['promptBlocks'] if receipt.get('exactDecodeDispatches')
                               else completed) + rounds
    expected_return_roots = (receipt['promptBlocks'] if receipt.get('exactDecodeReturns')
                             else completed) + rounds
    if gather:
        expected_dispatch_roots = expected_return_roots = 0
        receipt['gatherDecodeMsPerLayer'] = {}
        for role, log in logs.items():
            samples = re.findall(r'EP_GATHER round=(\d+) decode=(\d+) exchange_ns=(\d+)', log)
            if len(samples) != rounds or any(
                    int(number) != i + 1 or int(count) != 40 * receipt['outputs'] or int(ns) <= 0
                    for i, (number, count, ns) in enumerate(samples)):
                return False
            receipt['gatherDecodeMsPerLayer'][role] = [
                int(ns) / int(count) / 1e6 for _, count, ns in samples]
        reverse = coverage_receipt(logs['remote'], logs['main'], completed, inputs=receipt['inputs'],
                                   outputs=receipt['outputs'], rounds=rounds, gather=True)
        receipt['mainCoverage'] = reverse['remoteCoverage']
        receipt['remoteRouting'] = reverse['mainRouting']
        receipt['mainPromptCoverage'] = reverse['promptCoverage']
        receipt['coverageMatch'] &= reverse['coverageMatch'] and all(
            reverse['mainRouting'][layer]['peer'] + route['peer'] == route['slots'] and
            reverse['promptRouting'][layer]['routes'] + receipt['promptRouting'][layer]['routes']
            == 8 * (receipt['inputs'] - 1) * rounds
            for layer, route in receipt['mainRouting'].items())
    receipt['backendInstances'] = instances
    if (len({item['requestId'] for item in requests['main']}) != rounds or
            receipt['promptBlocksByRound'] != [item['promptBlocks'] for item in requests['main']] or
            any(item['promptBlocks'] == 0 or item['decodeBlocks'] == 0
                for item in requests['main']) or
            any(sum(item[key] for item in requests['main']) != receipt[key]
                for key in ('promptBlocks', 'decodeBlocks')) or
            not record_tokens(output, receipt, logs['main'], requests['main'])):
        return False
    return (receipt['coverageMatch'] and receipt['promptBlocks'] > 0 and
            receipt['decodeBlocks'] > 0 and traffic['main']['roots'] == expected_dispatch_roots and
            traffic['remote']['roots'] == expected_return_roots and
            receipt.get('splitGpu', False) and len(receipt.get('gpuProcesses', {})) == 2)


def record_tokens(output, receipt, log, requests):
    records = re.findall(r'^EP_TOKEN_TIMES round=(\d+) times_us=(\[.*\])$', log, re.M)
    if [int(round_id) for round_id, _ in records] != list(range(1, receipt['rounds'] + 1)):
        return False
    samples = []
    for index, (_, encoded) in enumerate(records):
        name = 'user' if index == 0 else 'user-warm'
        user_log = (output / (name + '.log')).read_text(errors='replace')
        match = re.search(r'^EP_MATCH .*?request_s=([\d.]+) start_us=(\d+) request=(\S+)$',
                          user_log, re.M)
        if not match or match[3] != requests[index]['requestId']:
            return False
        times = json.loads(encoded)
        intervals = [(b - a) / 1000 for a, b in zip(times, times[1:])]
        if (len(times) != receipt['outputs'] or min(intervals, default=1) <= 0 or
                times[0] <= int(match[2])):
            return False
        samples.append(dict(phase='cold' if index == 0 else 'warm',
                            requestSeconds=float(match[1]),
                            ttftToProviderMs=(times[0] - int(match[2])) / 1000,
                            decodeTokensPerSecond=(1000 * len(intervals) / sum(intervals)
                                                   if intervals else None),
                            decodeIntervals=timing_summary(intervals), timesUs=times,
                            **requests[index]))
    receipt['requests'] = samples
    return True


def paired_transfer_timing(output, receipt):
    with (output / 'main.log').open(errors='replace') as main, \
            (output / 'remote.log').open(errors='replace') as remote:
        normalized = tuple(role_log(log) for log in (main, remote))
        results = []
        for request in receipt['requests']:
            logs = (takewhile(lambda line: not line.startswith('EP_ROLE_DONE '), log)
                    for log in normalized)
            results.append(transfer_timing_receipt(
                *logs, request['promptBlocks'], request['decodeBlocks']))
    return results[0] if receipt['rounds'] == 1 else results


def exchange_wire_receipt(output, receipt):
    fields = ('interests', 'interestBytes', 'data', 'dataBytes')
    wire = {}
    detailed = receipt['timing']
    timing = (ExchangeTiming(receipt['requests'], gather=receipt.get('dualTrunk', False),
                             detailed=detailed)
              if not detailed or receipt.get('exactDecodeDispatches') else None)
    for role in ('main', 'remote'):
        totals = dict.fromkeys(fields, 0)
        names = set()
        face_windows_ms = []
        truncated = False
        with (output / (role + '.log')).open(errors='replace') as log:
            for line in log:
                if line.startswith('EP_EXCHANGE_WIRE_LIMIT '):
                    truncated = True
                if not line.startswith('EP_EXCHANGE_WIRE name='):
                    if timing:
                        timing.observe(role, line)
                    continue
                record = dict(item.split('=', 1) for item in line.split()[1:])
                if timing:
                    timing.record_wire(role, record)
                names.add(record['name'])
                for field in fields:
                    totals[field] += int(record[field])
                first = int(record['firstInterestUs'])
                last = int(record['lastDataUs'])
                if first and last >= first:
                    face_windows_ms.append((last - first) / 1000)
        wire[role] = {
            'exchangeRecords': len(names),
            'outgoingTotals': totals,
            'coverageMatchesFaceTotals': not truncated and all(
                totals[field] == receipt['traffic'][role][field] for field in fields),
            'interestToLastDataFaceWindowMs': timing_summary(face_windows_ms),
            'traceLimitReached': truncated,
        }
    if timing:
        if not all(stats['coverageMatchesFaceTotals'] for stats in wire.values()):
            raise ValueError('incomplete EP exchange trace')
        decode_path = output / 'decode-exchanges.csv'
        prefill_path = output / 'prefill-exchanges.csv'
        counts = dict(rows=0, pairedDispatches=0, pairedReturns=0)
        blocks = 0
        with decode_path.open('x', newline='') as decode, \
                prefill_path.open('x', newline='') as prefill:
            for row in timing.rows():
                if 'token' not in row:
                    if not blocks:
                        block_writer = csv.DictWriter(prefill, fieldnames=row.keys())
                        block_writer.writeheader()
                    block_writer.writerow(row)
                    blocks += 1
                    continue
                if not counts['rows']:
                    writer = csv.DictWriter(decode, fieldnames=row.keys())
                    writer.writeheader()
                writer.writerow(row)
                counts['rows'] += 1
                if detailed:
                    counts['pairedDispatches'] += row['dispatch_firstSendUs'] is not None
                    counts['pairedReturns'] += row['return_firstSendUs'] is not None
        receipt['terminalWire'] = timing.terminal
        receipt['decodeTiming'] = dict(file=decode_path.name, **counts)
        receipt['prefillTiming'] = dict(file=prefill_path.name, rows=blocks)
    return wire


def failed_role(path):
    with path.open('rb') as stream:
        stream.seek(max(0, os.fstat(stream.fileno()).st_size - 4096))
        return b'EP_ROLE_ERROR' in stream.read()


def sample_memory(receipt, processes):
    memory = receipt.setdefault('memory', {'system': {}, 'processes': {}})
    system = memory['system']
    meminfo = Path('/proc/meminfo').read_text()
    total = re.search(r'^MemTotal:\s+(\d+) kB$', meminfo, re.M)
    available = re.search(r'^MemAvailable:\s+(\d+) kB$', meminfo, re.M)
    if total and available:
        amount = int(available[1])
        system.setdefault('totalKiB', int(total[1]))
        system.setdefault('firstAvailableKiB', amount)
        system['minimumAvailableKiB'] = min(system.get('minimumAvailableKiB', amount), amount)
        system['samples'] = system.get('samples', 0) + 1

    pids = {name: proc.pid for name, proc in processes.items() if proc.poll() is None}
    for role, backend in receipt.get('gpuProcesses', {}).items():
        if role not in pids:
            continue
        try:
            if os.getpgid(backend['pid']) == pids[role]:
                pids[role + '-backend'] = backend['pid']
        except ProcessLookupError:
            pass
    for role, pid in pids.items():
        try:
            status = Path(f'/proc/{pid}/status').read_text()
        except (FileNotFoundError, ProcessLookupError):
            continue
        high = re.search(r'^VmHWM:\s+(\d+) kB$', status, re.M)
        if high:
            record = memory['processes'].setdefault(role, {'pid': pid, 'peakRssKiB': 0})
            record['peakRssKiB'] = max(record['peakRssKiB'], int(high[1]))


def sample_gpus(receipt):
    samples = subprocess.check_output([
        'nvidia-smi', '--query-gpu=index,uuid,memory.used', '--format=csv,noheader,nounits'],
        text=True, timeout=10)
    active = set()
    for line in samples.splitlines():
        index, uuid, used = map(str.strip, line.split(','))
        gpus = receipt.setdefault('gpu', {})
        peak = gpus.setdefault(index, dict(uuid=uuid, peakMiB=0))
        peak['peakMiB'] = max(peak['peakMiB'], int(used))
        if int(used) > 8000:
            active.add(index)
    if active == {'0', '1'}:
        receipt['splitGpu'] = True
        if 'gpuProcesses' not in receipt:
            rows = subprocess.check_output([
                'nvidia-smi', '--query-compute-apps=pid,gpu_uuid',
                '--format=csv,noheader,nounits'], text=True, timeout=10)
            processes = {}
            for row in rows.splitlines():
                pid, uuid = map(str.strip, row.split(','))
                if not pid.isdecimal():
                    continue
                try:
                    group = os.getpgid(int(pid))
                except ProcessLookupError:
                    continue
                for index, role in enumerate(('main', 'remote')):
                    if group == receipt['pids'][role]:
                        if uuid != receipt['gpu'][str(index)]['uuid']:
                            raise RuntimeError('wrong physical GPU for ' + role)
                        processes[role] = dict(pid=int(pid), uuid=uuid)
            if len(processes) == 2:
                receipt['gpuProcesses'] = processes


def check_tensor_cpu(processes, cpu, *, bind=False, batch_workers=False):
    counts = {}
    for role in ('main', 'remote', 'fast'):
        child = processes[role]
        if child.poll() is not None:
            raise RuntimeError(f'{role} exited before CPU affinity check')
        # Only the actor's threads, never its already running GPU child.
        tasks = Path(f'/proc/{child.pid}/task')
        face_cpu = cpu[role] if isinstance(cpu, dict) else cpu
        worker_cpu = cpu.get(role + 'Workers', face_cpu) if isinstance(cpu, dict) else cpu

        def expected_cpu(tid):
            return face_cpu if tid == child.pid else worker_cpu

        if bind:
            for task in tasks.iterdir():
                tid = int(task.name)
                os.sched_setaffinity(tid, {expected_cpu(tid)})
        tids = [int(task.name) for task in tasks.iterdir()]
        if child.pid not in tids or any(os.sched_getaffinity(tid) != {expected_cpu(tid)}
                                        for tid in tids):
            raise RuntimeError(f'{role} threads not confined to requested tensor CPUs')
        if batch_workers:
            # The actor's main thread pumps its Face. Keep it and Fast on SCHED_OTHER.
            for tid in tids:
                worker = role != 'fast' and tid != child.pid
                if bind and worker:
                    if os.sched_getscheduler(tid) != os.SCHED_OTHER:
                        raise RuntimeError(f'{role} worker {tid} needs normal scheduling')
                    os.sched_setscheduler(tid, os.SCHED_BATCH, os.sched_param(0))
                expected = os.SCHED_BATCH if worker else os.SCHED_OTHER
                if os.sched_getscheduler(tid) != expected:
                    raise RuntimeError(f'{role} thread {tid} has unexpected scheduling policy')
        counts[role] = len(tids)
    return counts


def owned_backend(processes, gpu_processes, role):
    actor = processes[role]
    pid = gpu_processes[role]['pid']
    proc = Path(f'/proc/{pid}')
    if actor.poll() is not None or os.getpgid(pid) != actor.pid:
        raise RuntimeError(f'{role} no longer owns the GPU backend')
    status = (proc / 'status').read_text()
    if not re.search(rf'^PPid:\s+{actor.pid}$', status, re.M):
        raise RuntimeError(f'{role} GPU backend is not a direct child')
    return proc


def check_strata_hosts(processes, gpu_processes, cpus, *, bind=False):
    """Bind only the GPU leaders, after Strata has applied its own host affinity."""
    targets = {}
    for role in ('main', 'remote'):
        proc = owned_backend(processes, gpu_processes, role)
        # SessionLoopScratch names the thread only after pinning it. GPU memory
        # can already be visible during startup. Retry on the next sample.
        if (proc / 'comm').read_text().strip() != 'strata-host':
            if bind:
                return False
            raise RuntimeError(f'{role} Strata host no longer ready')
        targets[role] = int(proc.name)
    for role, pid in targets.items():
        expected = {cpus[role]}
        if bind:
            os.sched_setaffinity(pid, expected)
        if os.sched_getaffinity(pid) != expected:
            raise RuntimeError(f'{role} Strata host CPU affinity changed')
    return True


def worker_start(task):
    # /proc stat field 22, after the parenthesized command which may contain spaces.
    return int((task / 'stat').read_text().rsplit(') ', 1)[1].split()[19])


def check_remote_worker(processes, receipt, executable, *, bind=False):
    """Locate the single-trunk relay reader once. Never pin auxiliary GPU threads."""
    proc = owned_backend(processes, receipt['gpuProcesses'], 'remote')
    pid = int(proc.name)
    if not (proc / 'exe').samefile(executable):
        raise RuntimeError('unexpected remote backend executable')
    workers = proc / 'task'
    cpu = receipt['tensorCpu']['cpu']['remoteWorkers']
    if bind:
        # __NR_recvfrom=45 is specific to Linux x86-64. Check the child ABI too.
        with (proc / 'exe').open('rb') as f:
            elf = f.read(20)
        if elf[:6] != b'\x7fELF\x02\x01' or elf[18:] != b'\x3e\x00':
            raise RuntimeError('remote worker binding requires an x86-64 ELF backend')
        env = (proc / 'environ').read_bytes().split(b'\0')
        roles = [v for v in env if v.startswith(b'STRATA_NDNSF_EP_ROLE=')]
        fds = [v.partition(b'=')[2] for v in env if v.startswith(b'STRATA_NDNSF_EP_MAIN_FD=')]
        if (roles != [b'STRATA_NDNSF_EP_ROLE=remote'] or len(fds) != 1 or
                not fds[0].isdigit() or not (proc / 'fd' / str(int(fds[0]))).is_socket()):
            raise RuntimeError('missing remote EP relay socket')
        matches = []
        for task in workers.iterdir():
            if task.name == proc.name:
                continue
            try:
                start = worker_start(task)
                call = (task / 'syscall').read_text().split()
            except (FileNotFoundError, ProcessLookupError):
                continue
            # NdnsfEpRelay::readBlock waits in recv(mainFd, header, 16, 0).
            if (len(call) >= 5 and call[0] == '45' and int(call[1], 0) == int(fds[0])
                    and int(call[3], 0) == 16 and int(call[4], 0) == 0):
                matches.append((task, start))
        if not matches:
            return  # Retry on the next existing startup sample, never guess a TID.
        if len(matches) != 1:
            raise RuntimeError('ambiguous remote relay reader')
        task, start = matches[0]
        tid = int(task.name)
        before = sorted(os.sched_getaffinity(tid))
        if cpu not in before or worker_start(task) != start:
            raise RuntimeError('remote worker changed or CPU outside initial affinity')
        os.sched_setaffinity(tid, {cpu})
        receipt['strataWorkerCpu'] = dict(pid=pid, tid=tid, cpu=cpu, before=before,
                                          startTicks=start, boundUs=time.monotonic_ns() // 1000,
                                          checkedRounds=0)
    worker = receipt.get('strataWorkerCpu')
    if not worker:
        raise RuntimeError('remote relay reader not found before round completion')
    tid = worker['tid']
    if (worker['pid'] != pid or worker_start(workers / str(tid)) != worker['startTicks']
            or os.sched_getaffinity(tid) != {cpu}):
        raise RuntimeError('remote worker identity or CPU affinity changed')
    if not bind:
        worker['checkedRounds'] += 1


def sha256(path):
    checksum = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            checksum.update(chunk)
    return checksum.hexdigest()


def prepare(config, work, edge_mac, exact_decode_returns, rounds, exact_decode_dispatches=False,
            direction_mac=False, dual_trunk=False):
    settings = json.loads(config.read_text())
    toy = 'fixture' in settings
    if toy:
        fixture = BINDIR.parent / 'libexec/ndnsf-tests/unit-tests'
        if Path(settings['fixture']) != fixture or rounds != 2 or dual_trunk or direction_mac:
            raise ValueError('protocol fixture requires installed unit-tests and two ordinary rounds')
        backend = {'fixture': str(fixture)}
    else:
        backend = {key: settings[key] for key in ('arguments', 'environment')}
    profile = json.dumps(backend, sort_keys=True, separators=(',', ':')).encode()
    ref = Path(settings['reference']).resolve(strict=True)
    oracle = json.loads(ref.read_text())
    common = dict(inputs=len(oracle['promptTokenIds']), outputs=oracle['maxNewTokens'],
                  profile='sha256:' + hashlib.sha256(profile).hexdigest(), edgeMac=edge_mac,
                  exactDecodeReturns=exact_decode_returns,
                  exactDecodeDispatches=exact_decode_dispatches, directionMac=direction_mac,
                  rounds=rounds)
    if toy:
        common['protocolFixture'] = True
    if dual_trunk:
        common.update(dualTrunk=True, edgeMac=True, directionMac=True, exactDecodeReturns=True,
                      exactDecodeDispatches=True)
    (work / 'providers.json').write_text(json.dumps(dict(common, backend=backend)))
    (work / 'user.json').write_text(json.dumps(dict(
        common, reference=str(ref), referenceSha256=settings['referenceSha256'])))
    return {**common, 'referenceSha256': settings['referenceSha256'],
            'sha256': {str(path): sha256(path) for path in (
                config, Path(__file__).resolve(), HERE / 'expert_coverage.py',
                POLICY, ACTOR, CONTROLLER, BINDIR / 'nfd',
                Path('/usr/local/lib/libndnsf-distributed-inference.so'),
                Path('/usr/local/lib/libndn-service-framework.so'),
                fixture if toy else Path(backend['arguments'][0]))}}


def run(config, output, work, timing=False, edge_mac=False, exact_decode_returns=False,
        rounds=1, provider_cpus=None, exact_decode_dispatches=False, direction_mac=False,
        fast_forwarder=False, tensor_cpu=None, tensor_batch_workers=False, dual_trunk=False,
        strata_host_cpus=None, share_remote_worker_cpu=False):
    provider_cpus = provider_cpus or {}
    receipt = prepare(config, work, edge_mac, exact_decode_returns, rounds, exact_decode_dispatches,
                      direction_mac, dual_trunk)
    toy = receipt.get('protocolFixture', False)
    facility = None
    if toy:
        if fast_forwarder or timing or share_remote_worker_cpu:
            raise ValueError('protocol fixture uses standard NFDs and EP counters')
        from ndnsf_distributed_inference.ops import cluster
        from ndnsf_distributed_inference.ops.minindn import MiniNdnFacility
        topology = HERE.parent / 'Topology/qwen-cpu-star.conf'
        hosts = ('requester', 'provider0', 'provider1', 'provider2', 'provider3', 'router')
        endpoints = {'controller': 'requester', 'user': 'requester', 'user-warm': 'requester',
                     'main': 'provider0', 'remote': 'provider1'}
        nodes = [dict(id=node, host=node, nfd=dict(socket=str(work / (node + '.sock')), port=6363))
                 for node in hosts]
        identities = dict(controller='controller', main='compute', remote='source-adapter/UAV1',
                          user='gs')
        deployment = dict(
            nodes=nodes, network=dict(group='/example/uav', routes=[]),
            platform=dict(topology=str(topology), topology_sha256='sha256:' + sha256(topology)),
            actors=[dict(node=endpoints[name], identity='/example/uav/' + path, external=False,
                         kind={'user': 'requester', 'controller': 'controller'}.get(name, 'provider'))
                    for name, path in identities.items()])
        state = dict(boot_id=secrets.token_hex(16), configuration_sha256=hashlib.sha256(
            json.dumps(deployment, sort_keys=True).encode()).hexdigest())
        receipt['deployment'] = deployment
        facility = MiniNdnFacility(deployment, output, state, time.monotonic() + 240)
    if share_remote_worker_cpu:
        if (dual_trunk or not strata_host_cpus or not isinstance(tensor_cpu, dict)
                or 'remoteWorkers' not in tensor_cpu):
            raise ValueError('remote worker binding requires single-trunk host and poll CPUs')
        executable = json.loads((work / 'providers.json').read_text())['backend']['arguments'][0]
    receipt['providerCpus'] = {
        'hostAllowed': sorted(os.sched_getaffinity(0)),
        'requested': {role: sorted(cpus) for role, cpus in provider_cpus.items()},
        'effective': {},
    }
    processes = {}
    stop = work / 'stop'
    private = work / 'private'
    schema = private / 'config/trust-schema.conf'
    socket = work / 'nfd.sock'
    routes = {}
    if fast_forwarder:
        fast = BINDIR / 'fast-ndn-forwarding'
        receipt['sha256'][str(fast)] = sha256(fast)
        routes = {'main': '/example/uav/compute/NDNSF-DI/tensor',
                  'remote': '/example/uav/source-adapter/UAV1/NDNSF-DI/tensor'}
        receipt['fastForwarder'] = routes
    sockets = {role: work / (role + '.sock') for role in routes}
    poll_tensors = isinstance(tensor_cpu, dict) and 'mainWorkers' in tensor_cpu
    env = dict(PATH='/usr/local/bin:/usr/bin:/bin', LD_LIBRARY_PATH='/usr/local/lib',
               NDN_CLIENT_TRANSPORT='unix://' + str(socket), NDN_LOG='*=WARN')
    with (output / 'trust.log').open('w') as log:
        subprocess.run(['bash', FIXTURES / 'prepare_spec226_keychain.sh', work,
                        FIXTURES / 'trust-schema.conf'], cwd=work, check=True, timeout=120,
                       stdout=log, stderr=subprocess.STDOUT)
    (private / 'controller').mkdir()
    ring = private / 'controller/controller-abe.keyring'
    with ring.open('x') as keys:
        keys.write('controller-abe ' + secrets.token_hex(32) + '\n')
    (work / 'nfd.conf').write_text(
        'general {}\nlog { default_level WARN }\ntables {\ncs_max_packets 0\n'
        'strategy_choice {\n/example/uav /localhost/nfd/strategy/multicast\n}\n}\n'
        f'face_system {{ unix {{ path "{socket}" }} tcp {{ listen no }} '
        'udp { listen no mcast no } }\n'
        'authorizations { authorize {\ncertfile any\nprivileges {\nfaces\nfib\n'
        'strategy-choice\ncs\n}\n} }\nrib { localhost_security { trust-anchor { type any } } }\n')
    receipt.update(start=time.time(), pids={}, exits={}, forced=[], remainingGroups=[], success=False,
                   timing=timing)

    def launch(name, slug, *args):
        check_interrupted()
        home = work / name
        home.mkdir()
        store = private / 'identities' / slug / 'keychain' if slug else home
        local = dict(env, HOME=str(home), XDG_CONFIG_HOME=str(home / 'config'),
                     XDG_DATA_HOME=str(home / 'data'), XDG_CACHE_HOME=str(home / 'cache'),
                     NDNSF_CONFIG=str(home / 'ndnsf.conf'),
                     NDN_CLIENT_PIB='pib-sqlite3:' + str(store / 'pib'),
                     NDN_CLIENT_TPM='tpm-file:' + str(store / 'tpm'))
        if name in sockets:
            if poll_tensors:
                local['NDNSF_EP_POLL'] = '1'
            local['NDNSF_EP_TENSOR_SOCKET'] = str(sockets[name])
        if name == 'controller':
            local.update(NDNSF_FILE_KEYRING=str(ring),
                         NDNSF_CONTROLLER_GENERATION_STATE=str(ring.with_name('generation.state')))
        if timing and name in ('main', 'remote'):
            local.update(NDNSF_DI_RUNTIME_TIMING='1', NDNSF_DI_PUBLISH_TIMING='1',
                         NDNSF_DI_DECODE_TIMING='1', NDNSF_EXACT_DATA_VALIDATOR_TIMING='1')
        with (output / (name + '.log')).open('w') as log:
            if facility:
                node = name[4:] if name.startswith('nfd.') else endpoints[name]
                local['NDN_CLIENT_TRANSPORT'] = 'unix://' + str(work / (node + '.sock'))
                launch_process = facility.launcher(node)
            else:
                launch_process = subprocess.Popen
            child = launch_process(list(map(str, args)), cwd=home, env=local, stdout=log,
                                   stderr=subprocess.STDOUT, start_new_session=True)
            processes[name] = child
            receipt['pids'][name] = child.pid
        return child

    def wait_for(name, message, timeout=50):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            check_interrupted()
            for label, proc in processes.items():
                if proc.poll() is not None and label not in ('user', 'user-warm'):
                    raise RuntimeError(f'{label} exited {proc.returncode}, see {label}.log')
            if name == 'fast':
                if all(path.is_socket() for path in sockets.values()):
                    return
            elif name == 'nfd' or name.startswith('nfd.'):
                if (socket if name == 'nfd' else work / (name[4:] + '.sock')).is_socket():
                    return
            else:
                with (output / (name + '.log')).open(errors='replace') as log:
                    if any(message in line for line in log):
                        return
            time.sleep(0.1)
        raise TimeoutError(name + ' ' + message)

    try:
        if facility:
            facility.start(check_interrupted)
            for node in nodes:
                name = 'nfd.' + node['id']
                conf = work / (name + '.conf')
                conf.write_text(cluster._nfd_config(node['nfd']['socket'], node['nfd']['port']))
                launch(name, None, BINDIR / 'nfd', '--config', conf)
            for node in hosts:
                wait_for('nfd.' + node, 'socket', 10)
                child, message = facility.management(node, [
                    'nfdc', 'strategy', 'set', 'prefix', '/example/uav',
                    'strategy', '/localhost/nfd/strategy/multicast'])
                if child.returncode:
                    raise RuntimeError(message)
            facility.routes(output, check_interrupted)
        else:
            launch('nfd', None, BINDIR / 'nfd', '--config', work / 'nfd.conf')
            wait_for('nfd', 'socket', 10)
        if fast_forwarder:
            flags = [arg for role, prefix in routes.items()
                     for arg in ('--route', prefix, sockets[role])]
            if poll_tensors:
                flags.extend(('--workers', '1', '--poll-after-read'))
            launch('fast', None, fast, *flags)
            wait_for('fast', 'sockets', 10)
        launch('controller', 'controller', CONTROLLER, '--controller-prefix',
               '/example/uav/controller', '--policy-file', POLICY, '--trust-schema', schema,
               '--run-for-ms', str(3900000 * rounds))
        wait_for('controller', 'NDNSF_CONTROLLER_READY')
        for role, slug in [('main', 'compute'), ('remote', 'source-adapter-UAV1')]:
            cpus = provider_cpus.get(role)
            prefix = ('taskset', '--cpu-list', ','.join(map(str, sorted(cpus)))) if cpus else ()
            launch(role, slug, *prefix, ACTOR, role, schema, work / 'providers.json', stop)
        for role in ('main', 'remote'):
            wait_for(role, 'EP_PROVIDER_READY')
            effective = os.sched_getaffinity(processes[role].pid)
            receipt['providerCpus']['effective'][role] = sorted(effective)
            if role in provider_cpus and effective != provider_cpus[role]:
                raise RuntimeError(f'{role} affinity differs from the requested CPU list')
        if facility:
            facility.snapshot(output, check_interrupted, 'before')
        else:
            sample_gpus(receipt)
        sample_memory(receipt, processes)
        if not toy and any(item['peakMiB'] > 256 for item in receipt['gpu'].values()):
            raise RuntimeError('expected idle qualification GPUs')
        for round_id in range(1, rounds + 1):
            requester = 'user' if round_id == 1 else 'user-warm'
            user = launch(requester, 'gs', ACTOR, 'user', schema, work / 'user.json', stop)
            deadline = time.monotonic() + (60 if toy else 3670)
            while user.poll() is None:
                check_interrupted()
                if time.monotonic() >= deadline:
                    raise TimeoutError(f'{requester} did not finish')
                for name in processes:
                    if name in ('user', 'user-warm'):
                        continue
                    if processes[name].poll() is not None:
                        raise RuntimeError(f'{name} stopped during {requester}')
                if any(failed_role(output / (role + '.log')) for role in ('main', 'remote')):
                    raise RuntimeError('provider failed, see role logs')
                if not toy:
                    sample_gpus(receipt)
                if (tensor_cpu is not None and 'tensorCpu' not in receipt and
                        'gpuProcesses' in receipt):
                    counts = check_tensor_cpu(processes, tensor_cpu, bind=True,
                                              batch_workers=tensor_batch_workers)
                    receipt['tensorCpu'] = dict(cpu=tensor_cpu, boundUs=time.monotonic_ns() // 1000,
                                                threads=counts, rounds=[])
                    if tensor_batch_workers:
                        receipt['tensorCpu']['batchWorkers'] = True
                if (strata_host_cpus and 'strataHostCpu' not in receipt and
                        'gpuProcesses' in receipt and
                        check_strata_hosts(processes, receipt['gpuProcesses'],
                                           strata_host_cpus, bind=True)):
                    receipt['strataHostCpu'] = dict(cpu=strata_host_cpus,
                                                    boundUs=time.monotonic_ns() // 1000,
                                                    checkedRounds=0)
                if (share_remote_worker_cpu and 'strataHostCpu' in receipt and
                        'strataWorkerCpu' not in receipt):
                    check_remote_worker(processes, receipt, executable, bind=True)
                sample_memory(receipt, processes)
                time.sleep(1)
            if user.returncode != 0 or 'EP_MATCH ' not in (output / (requester + '.log')).read_text():
                raise RuntimeError(f'{requester} exited {user.returncode}, see its log')
            for role in ('main', 'remote'):
                wait_for(role, f'EP_ROLE_DONE role={role} round={round_id} ', 15)
            if tensor_cpu is not None:
                if 'tensorCpu' not in receipt:
                    raise RuntimeError('both GPU backends required before tensor CPU binding')
                counts = check_tensor_cpu(processes, tensor_cpu, batch_workers=tensor_batch_workers)
                receipt['tensorCpu']['rounds'].append(counts)
            if strata_host_cpus:
                if 'strataHostCpu' not in receipt:
                    raise RuntimeError('both Strata hosts required before CPU binding')
                check_strata_hosts(processes, receipt['gpuProcesses'], strata_host_cpus)
                receipt['strataHostCpu']['checkedRounds'] += 1
            if share_remote_worker_cpu:
                check_remote_worker(processes, receipt, executable)
        if facility:
            facility.snapshot(output, check_interrupted, 'after')
        receipt['success'] = True
    finally:
        stop.touch()
        for name, child in reversed(processes.items()):
            reap(name, child, receipt)
        if facility:
            receipt['success'] &= facility.close()
            receipt['facility'] = facility.record
        receipt['success'] &= not (stop_signal or receipt['forced'] or receipt['remainingGroups'] or
                                   any(receipt['exits'].values()))
        if receipt['success']:
            receipt['success'] = check_roles(output, receipt)
        if receipt['success'] and not toy:
            try:
                if timing:
                    receipt['transferTiming'] = paired_transfer_timing(output, receipt)
                receipt['exchangeWire'] = exchange_wire_receipt(output, receipt)
            except (KeyError, ValueError, OSError) as error:
                receipt.update(success=False, timingError=str(error))
        receipt['wall'] = time.time() - receipt['start']
        (output / 'result.json').write_text(json.dumps(receipt, indent=2) + '\n')
    if not receipt['success']:
        raise RuntimeError('incomplete EP qualification, see result.json')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('config', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--support-cpus', help='CPUs for launcher, NFDs, controller and requester')
    parser.add_argument('--timing', action='store_true',
                        help='collect detailed C++ transfer timings for diagnosis')
    parser.add_argument('--edge-mac', action='store_true',
                        help='use plan-issued edge MACs for the private EP tensor stream')
    parser.add_argument('--exact-decode-returns', action='store_true',
                        help='fetch authenticated decode return segments with plan-derived sizes')
    parser.add_argument('--exact-decode-dispatches', action='store_true',
                        help='fetch fixed-size dispatch segments after the first decode dispatch')
    parser.add_argument('--direction-mac', action='store_true',
                        help='enable direction MACs for the native EP transfer')
    parser.add_argument('--dual-trunk', action='store_true',
                        help='authorize both trunks and exchange local expert rows with EP3')
    parser.add_argument('--fast-forwarder', action='store_true',
                        help='route exact tensor packets over private Fast sockets, keeping NFD control')
    parser.add_argument('--rounds', type=int, choices=(1, 2), default=1,
                        help='run a cold request, optionally followed by a retained-backend warm request')
    placement = parser.add_mutually_exclusive_group()
    placement.add_argument('--provider-cpus', nargs=2, metavar=('MAIN', 'REMOTE'),
                           help='pin main and remote EP providers to nonoverlapping CPU lists')
    placement.add_argument('--tensor-cpu', type=int, metavar='CPU',
                           help='pin both Provider processes and Fast to one CPU after GPU startup')
    placement.add_argument('--tensor-cpus', nargs=3, type=int,
                           metavar=('MAIN', 'REMOTE', 'FAST'),
                           help='pin each Provider process and Fast to one CPU after GPU startup')
    placement.add_argument('--tensor-poll-cpus', nargs=5, type=int,
                           metavar=('MAIN_FACE', 'MAIN_WORKER', 'REMOTE_FACE', 'REMOTE_WORKER', 'FAST'),
                           help='use dedicated CPUs and bounded Provider polling with direction MAC')
    parser.add_argument('--strata-host-cpus', nargs=2, type=int, metavar=('MAIN', 'REMOTE'),
                        help='pin the two Strata host threads separately with --tensor-poll-cpus')
    parser.add_argument('--share-remote-worker-cpu', action='store_true',
                        help='pin the single-trunk Strata relay reader to REMOTE_WORKER '
                             '(Linux x86-64 with readable /proc task syscalls)')
    parser.add_argument('--tensor-batch-workers', action='store_true',
                        help='use Linux SCHED_BATCH for non-main Provider threads on tensor CPUs')
    args = parser.parse_args()
    if args.share_remote_worker_cpu:
        if args.dual_trunk:
            parser.error('--share-remote-worker-cpu is unavailable with --dual-trunk')
        if not args.strata_host_cpus:
            parser.error('--share-remote-worker-cpu needs --strata-host-cpus')
        if sys.platform != 'linux' or os.uname().machine != 'x86_64':
            parser.error('--share-remote-worker-cpu requires Linux x86-64')
    if args.exact_decode_returns and not args.edge_mac:
        parser.error('--exact-decode-returns needs --edge-mac')
    if args.exact_decode_dispatches and not args.exact_decode_returns:
        parser.error('--exact-decode-dispatches needs --exact-decode-returns')
    if args.direction_mac and not args.exact_decode_dispatches:
        parser.error('--direction-mac needs --exact-decode-dispatches')
    tensor_cpu = args.tensor_cpu
    if args.tensor_cpus is not None:
        tensor_cpu = dict(zip(('main', 'remote', 'fast'), args.tensor_cpus))
    if args.tensor_poll_cpus is not None:
        tensor_cpu = dict(zip(('main', 'mainWorkers', 'remote', 'remoteWorkers', 'fast'),
                              args.tensor_poll_cpus))
    if tensor_cpu is not None:
        option = ('--tensor-poll-cpus' if args.tensor_poll_cpus else
                  '--tensor-cpus' if args.tensor_cpus else '--tensor-cpu')
        if not args.fast_forwarder:
            parser.error(f'{option} needs --fast-forwarder')
        if args.tensor_poll_cpus:
            if not (args.dual_trunk or args.direction_mac):
                parser.error(f'{option} needs --dual-trunk or --direction-mac')
            if args.tensor_batch_workers:
                parser.error(f'{option} incompatible with --tensor-batch-workers')
            if len(set(args.tensor_poll_cpus)) != 5:
                parser.error(f'{option} needs five distinct CPUs')
        selected = args.tensor_poll_cpus or args.tensor_cpus or [args.tensor_cpu]
        if not set(selected) <= os.sched_getaffinity(0):
            parser.error(f'{option} outside allowed CPUs')
    elif args.tensor_batch_workers:
        parser.error('--tensor-batch-workers needs --tensor-cpu or --tensor-cpus')
    strata_host_cpus = None
    if args.strata_host_cpus:
        if not args.tensor_poll_cpus:
            parser.error('--strata-host-cpus needs --tensor-poll-cpus')
        if len(set(args.tensor_poll_cpus + args.strata_host_cpus)) != 7:
            parser.error('--strata-host-cpus with --tensor-poll-cpus needs seven distinct CPUs')
        if not set(args.strata_host_cpus) <= os.sched_getaffinity(0):
            parser.error('--strata-host-cpus outside allowed CPUs')
        strata_host_cpus = dict(zip(('main', 'remote'), args.strata_host_cpus))
    provider_cpus = {}
    if args.provider_cpus is not None:
        allowed = os.sched_getaffinity(0)
        try:
            main, remote = (parse_cpu_mask(mask, allowed) for mask in args.provider_cpus)
        except ValueError as error:
            parser.error(f'--provider-cpus: {error}')
        if main & remote:
            parser.error('--provider-cpus main and remote masks must not intersect')
        provider_cpus = {'main': main, 'remote': remote}
    if args.support_cpus:
        if not provider_cpus:
            parser.error('--support-cpus requires --provider-cpus')
        try:
            support = parse_cpu_mask(args.support_cpus, os.sched_getaffinity(0))
        except ValueError as error:
            parser.error(f'--support-cpus: {error}')
        for cpu in main | remote:
            siblings = Path(f'/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list')
            group = parse_cpu_mask(siblings.read_text().strip(), os.sched_getaffinity(0))
            if not group <= (main if cpu in main else remote) or support & group:
                parser.error('isolation requires exclusive whole Provider cores')
        os.sched_setaffinity(0, support)
        if os.sched_getaffinity(0) != support:
            parser.error('support CPU affinity mismatch')
    signal.signal(signal.SIGTERM, interrupted)
    signal.signal(signal.SIGINT, interrupted)
    os.umask(0o077)
    args.output.mkdir()
    with tempfile.TemporaryDirectory(prefix='ep-actors-', dir='/tmp') as temp:
        run(args.config.resolve(strict=True), args.output.resolve(), Path(temp),
            args.timing, args.edge_mac, args.exact_decode_returns, args.rounds,
            provider_cpus, args.exact_decode_dispatches, args.direction_mac, args.fast_forwarder,
            tensor_cpu, args.tensor_batch_workers, args.dual_trunk, strata_host_cpus,
            args.share_remote_worker_cpu)
