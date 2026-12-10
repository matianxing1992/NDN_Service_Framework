"""Own native children in one PID namespace; the allocation owns host-node audit."""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time

from . import cluster
from .allocation_topology import deployment_management_commands
from .container import (gguf_job_tmp, gguf_staging_inputs, gpu_slots, load_frozen,
                        load_gpu_allocation, management_role_id, read_gpu_probe,
                        stage_gguf_material, step_visibility)
from .deployment_config import (REPO_MANIFEST_BENCHMARK_OPTIONS, _check_installed_files,
                                _identifier, _name, _read_json)
from .processes import owned_state, write_json


_CANCEL_CHECK_INTERVAL = 1.0
_ROUTE_READBACK_ATTEMPTS = 20
_ROUTE_READBACK_INTERVAL = 0.1
_GGUF_SAMPLE_INTERVAL = 0.25


def _receipt(state, target):
    payload = {key: state.get(key) for key in (
        'deployment_id', 'boot_id', 'configuration_sha256', 'release_sha256',
        'role_id', 'role_kind', 'node_id', 'host', 'job_id', 'step_id', 'pid_namespace',
        'status', 'readiness', 'execution', 'exit_code', 'failure', 'launches', 'cleanup',
        'started_at', 'wall_seconds', 'gpu_visibility', 'logical_devices', 'gpu_admission',
        'runtime_timing', 'image_inspection', 'gguf_staging')}
    payload.update(schema='ndnsf-di-node-role-v1',
                   cleanup_scope=('HOST_AND_NATIVE_PROCESS_GROUPS' if state.get('host_container')
                                  else 'PID_NAMESPACE'),
                   host_audit='UNKNOWN')
    if 'requester_edge' in state:
        payload['requester_edge'] = state['requester_edge']
    if 'gguf_process_samples' in state:
        payload['gguf_process_samples'] = state['gguf_process_samples']
    if 'wan_clip_archive' in state:
        payload['wan_clip_archive'] = state['wan_clip_archive']
    write_json(target, payload)
    return payload


def _archive_wan_clip(source, destination, max_bytes, guard):
    """Copy the exact native output inside its owning Slurm step."""
    guard()
    if not source.exists():
        raise cluster.ClusterError('WAN_CLIP_ARCHIVE_SOURCE_MISSING:' + str(source))
    info = source.lstat()
    if (not stat.S_ISDIR(info.st_mode) or source.resolve() != source or
            info.st_uid != os.getuid()):
        raise cluster.ClusterError('WAN_CLIP_ARCHIVE_SOURCE_INVALID')
    files = {}
    for path in sorted(source.iterdir()):
        guard()
        info = path.lstat()
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or
                not re.fullmatch(r'manifest\.json|frames\.rgb24|trace-[0-9]+\.bundle', path.name)):
            raise cluster.ClusterError('WAN_CLIP_ARCHIVE_MEMBER_INVALID:' + path.name)
        files[path.name] = info.st_size
    total = sum(files.values())
    if not files.get('manifest.json') or not files.get('frames.rgb24') or total > max_bytes:
        raise cluster.ClusterError('WAN_CLIP_ARCHIVE_INCOMPLETE_OR_OVER_BUDGET')

    try:
        with cluster._lock(destination.parent):
            if destination.exists() or destination.is_symlink():
                raise cluster.ClusterError('WAN_CLIP_ARCHIVE_DESTINATION_EXISTS:' + str(destination))
            with tempfile.TemporaryDirectory(prefix='.wan-archive-', dir=destination.parent) as partial:
                staging = Path(partial) / 'clip'
                staging.mkdir(mode=0o700)
                digests = {}
                for name, size in files.items():
                    digest = hashlib.sha256()
                    copied = 0
                    target = staging / name
                    with (source / name).open('rb') as reader, target.open('xb') as writer:
                        for block in iter(lambda: reader.read(1024 * 1024), b''):
                            guard()
                            copied += len(block)
                            if copied > size:
                                raise cluster.ClusterError('WAN_CLIP_ARCHIVE_SOURCE_CHANGED:' + name)
                            writer.write(block)
                            digest.update(block)
                        writer.flush()
                        os.fsync(writer.fileno())
                    verified = hashlib.sha256()
                    with target.open('rb') as reader:
                        for block in iter(lambda: reader.read(1024 * 1024), b''):
                            guard()
                            verified.update(block)
                    if copied != size or verified.digest() != digest.digest():
                        raise cluster.ClusterError('WAN_CLIP_ARCHIVE_READBACK_MISMATCH:' + name)
                    digests[name] = 'sha256:' + digest.hexdigest()
                guard()
                # Only a complete directory is made visible. The destination
                # parent uses the same owner lock for concurrent publications.
                if destination.exists() or destination.is_symlink():
                    raise cluster.ClusterError('WAN_CLIP_ARCHIVE_DESTINATION_EXISTS:' + str(destination))
                os.rename(staging, destination)
    except OSError as error:
        raise cluster.ClusterError('WAN_CLIP_ARCHIVE_IO:' + str(error)) from error
    return dict(path=str(destination), bytes=total, files=len(files),
                manifest_sha256=digests['manifest.json'])


def _container_command(args, argv, *, separate_session=True):
    command = [sys.executable, '-I', '-m', 'ndnsf_distributed_inference.ops.container',
               '--deployment', str(args.deployment), '--boot-id', args.boot_id,
               '--configuration-sha256', args.configuration_sha256,
               '--release-sha256', args.release_sha256, '--timeout', str(args.timeout)]
    command += (['--actor', args.actor] if args.actor else
                ['--management', args.management, '--node', args.node])
    if args.debug:
        command.append('--debug')
    if getattr(args, 'timing', False):
        command.append('--timing')
    return [*command, '--', *(['/usr/bin/setsid'] if separate_session else []), *argv]


def _stop_container_launcher(child):
    # Popen owns this unreaped direct child and its newly created session.
    # Do not use this transient ownership proof for persisted recovery.
    result = {'forced': False}
    if child.poll() is not None:
        return dict(result, exitCode=child.returncode)
    try:
        os.killpg(child.pid, signal.SIGTERM)
        child.wait(timeout=5)
    except ProcessLookupError:
        child.wait(timeout=5)
    except subprocess.TimeoutExpired:
        if child.poll() is None:
            os.killpg(child.pid, signal.SIGKILL)
            result['forced'] = True
        child.wait(timeout=5)
    return dict(result, exitCode=child.returncode)


def _native_container_process(child, expected_exe, bindings):
    """Find one owned native descendant, never another matching deployment."""
    from .allocation import _job_cgroup
    matches = []
    for entry in Path('/proc').iterdir():
        if not entry.name.isdigit():
            continue
        try:
            proof = cluster.process_identity(int(entry.name))
            if (not proof or proof['uid'] != os.getuid() or proof.get('exe') != expected_exe or
                    proof.get('bindings') != bindings or proof['pgid'] != proof['pid']):
                continue
            current = proof['pid']
            for _ in range(64):
                if current == child.pid:
                    break
                fields = (Path('/proc') / str(current) / 'stat').read_text().rsplit(')', 1)[1].split()
                current = int(fields[1])
                if current <= 1:
                    break
            if current != child.pid:
                continue
            cgroup = (entry / 'cgroup').read_text()
            step = os.environ['SLURM_STEP_ID']
            if (not _job_cgroup(cgroup, os.environ['SLURM_JOB_ID']) or not re.search(
                    r'(?:^|/)step[_-]' + re.escape(step) + r'(?:/|\.|$)', cgroup)):
                continue
            status = (entry / 'status').read_text().splitlines()
            pids = [int(value) for line in status if line.startswith('NSpid:')
                    for value in line.split()[1:]]
            if not pids or pids[0] != proof['pid']:
                continue
            namespace = os.readlink(entry / 'ns/pid')
            matches.append((proof, pids[-1], namespace))
        except (OSError, ValueError, KeyError, IndexError, UnicodeError):
            continue
    if len(matches) > 1:
        raise cluster.ClusterError('NATIVE_CONTAINER_PROCESS_AMBIGUOUS')
    return matches[0] if matches else None


class _ContainerChild:
    """Expose the native host PID while retaining the owned launcher wait handle."""

    def __init__(self, child, proof):
        self.child = child
        self.pid = proof['pid']

    @property
    def returncode(self):
        return self.child.returncode

    def poll(self):
        return self.child.poll()

    def wait(self, timeout=None):
        return self.child.wait(timeout=timeout)


def _gguf_gpu_memory(pid, devices):
    """Read this Provider's device memory from the host driver."""
    output = subprocess.check_output([
        'nvidia-smi', '--query-compute-apps=gpu_uuid,pid,used_gpu_memory',
        '--format=csv,noheader,nounits'], text=True, stderr=subprocess.DEVNULL,
        timeout=_GGUF_SAMPLE_INTERVAL)
    memory = dict.fromkeys(devices, 0)
    for line in output.splitlines():
        uuid, owner, amount = (field.strip() for field in line.split(','))
        if uuid in memory and owner == str(pid):
            memory[uuid] = int(amount) * (1 << 20)
    return memory


def _append_gguf_process_sample(state, proof):
    """Sample the admitted native Provider rather than its staging or image helpers."""
    series = state['gguf_process_samples']
    if series['error']:
        return
    ownership = owned_state(proof)
    if ownership == 'UNKNOWN':
        series['error'] = 'Provider process ownership could not be verified'
    if ownership != 'RUNNING':
        return
    proc = Path('/proc') / str(proof['pid'])
    try:
        if series['count'] == 0:
            # Match NativeWorkStatistics' Linux clock domain so the samples can
            # bound native request windows on this node.
            boot = Path('/proc/sys/kernel/random/boot_id').read_text().strip()
            offsets = Path('/proc/self/timens_offsets').read_text().splitlines()
            seconds, nanos = next(line.split()[1:] for line in offsets
                                  if line.split()[:1] == ['monotonic'])
            series['clockDomain'] = f'linux-monotonic:{boot}:{int(seconds)}:{int(nanos)}'
        try:
            io = dict(line.split(':', 1) for line in (proc / 'io').read_text().splitlines())
        except (FileNotFoundError, PermissionError):
            # Some kernels expose memory counters without per-process I/O accounting.
            io = {}
        read_bytes = io.get('read_bytes')
        time_ns = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
        rss = next(line.split()[1] for line in (proc / 'status').read_text().splitlines()
                   if line.startswith('VmHWM:'))
        sample = dict(steadyNs=time_ns, readBytes=None if read_bytes is None else int(read_bytes),
                      peakRssBytes=int(rss) * 1024)
        if series.get('gpuUuids') and not series['gpuError']:
            try:
                sample['gpuMemoryBytes'] = _gguf_gpu_memory(proof['pid'], series['gpuUuids'])
                sample['gpuSteadyNs'] = time.clock_gettime_ns(time.CLOCK_MONOTONIC)
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                series['gpuError'] = str(error) or type(error).__name__
        if owned_state(proof) != 'RUNNING':
            return
        mode = 'a' if series['count'] else 'x'
        with Path(series['file']).open(mode) as out:
            out.write(json.dumps(sample, sort_keys=True) + '\n')
        series['count'] += 1
    except FileNotFoundError:
        if owned_state(proof) == 'RUNNING':
            series['error'] = 'Provider process accounting is unavailable'
    except (OSError, ValueError, KeyError, StopIteration) as error:
        series['error'] = str(error) or type(error).__name__


def _gguf_slurm_memory():
    """Record the memory binding of this role before staging its shards."""
    from .allocation import _job_cgroup

    try:
        allocation = int(os.environ['SLURM_MEM_PER_NODE']) << 20
        if allocation <= 0:
            raise ValueError('missing per-node memory allocation')
        groups = Path('/proc/self/cgroup').read_text().splitlines()
        group = next((line[3:] for line in groups if line.startswith('0::')), None)
        if group is None:
            return dict(slurmAllocatedBytes=allocation, cgroupLimitBytes=None)
        if not _job_cgroup(group, os.environ['SLURM_JOB_ID']):
            raise ValueError('role is outside its Slurm job cgroup')
        root = Path('/sys/fs/cgroup')
        scope = root / group.lstrip('/')
        limits = []
        for directory in (scope, *scope.parents):
            if directory == root:
                break
            bound = directory / 'memory.max'
            if bound.is_file():
                value = bound.read_text().strip()
                if value != 'max':
                    limits.append(int(value))
        limit = min(limits, default=None)
        return dict(slurmAllocatedBytes=allocation, cgroupLimitBytes=limit, cgroup=group)
    except (OSError, ValueError, KeyError) as error:
        raise cluster.ClusterError('CONTAINER_GGUF_MEMORY_BINDING:' + str(error)) from error


def _inspect_container_install(args, config, by_kind, state, root, env, guard):
    # This existing C++ worker waits for a complete input frame before doing
    # any assembly. Keep its pipe empty and open while inspecting the image.
    relative = 'libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker'
    executable = str(Path(config['release']['prefix']) / relative)
    inspection = dict(status='STARTING', purpose='IMAGE_ROOT_INSPECTION', expectedExitCode=2,
                      exitCheck='CODE_ONLY')
    state['image_inspection'] = inspection
    bindings = {key: env[key] for key in ('NDNSF_DEPLOYMENT_ACTOR_ID',
                'NDNSF_DEPLOYMENT_BOOT_ID', 'NDNSF_DEPLOYMENT_CONFIG_SHA256')}
    child = subprocess.Popen(_container_command(args, [executable, '--stdio-v1',
        '--metadata-bytes', '0']), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, env=env, start_new_session=True)
    proof = None
    failed = False
    try:
        while True:
            guard()
            match = _native_container_process(child, executable, bindings)
            if match:
                proof, _, namespace = match
                inspection.update(native_proof=proof, pid_namespace=namespace)
                break
            if child.poll() is not None:
                # A failed launcher may exit before its native child exists.
                # Preserve bounded diagnostics without waiting for pipe EOF
                # from a descendant that may still hold the write descriptor.
                os.set_blocking(child.stdout.fileno(), False)
                try:
                    data = os.read(child.stdout.fileno(), 4097)
                except BlockingIOError:
                    data = b''
                inspection.update(exitCode=child.returncode, outputBytes=len(data),
                                  outputHex=data[:4096].hex(),
                                  outputTruncated=len(data) > 4096)
                raise cluster.ClusterError('IMAGE_INSPECTION_HOLDER_EXIT:' + str(child.returncode))
            time.sleep(0.02)
        write_json(root / 'state.json', state)
        _check_installed_files(config['release'],
            _read_json(Path(config['release']['manifest'])), by_kind,
            image_root=Path('/proc') / str(proof['pid']) / 'root', extra_programs=(relative,))
        guard()
        child.stdin.close()
        child.stdin = None
        child.wait(timeout=5)
        data = child.stdout.read(4097)
        inspection.update(exitCode=child.returncode, outputBytes=len(data),
                           outputHex=data.hex() if len(data) <= 4096 else None)
        if child.returncode != 2 or len(data) > 4096:
            raise cluster.ClusterError('IMAGE_INSPECTION_HOLDER_EXIT')
        inspection['status'] = 'VERIFIED'
    except BaseException:
        failed = True
        inspection['status'] = 'FAILED'
        raise
    finally:
        errors = []
        try:
            if proof is not None:
                inspection['cleanup'] = cluster.stop_owned(proof)
                if (inspection['cleanup']['status'] != 'ZERO' or
                        inspection['cleanup'].get('forced')):
                    errors.append('native holder cleanup unverified or forced')
        except Exception as error:
            errors.append(str(error))
        try:
            inspection['launcher_cleanup'] = _stop_container_launcher(child)
            if inspection['launcher_cleanup']['forced']:
                errors.append('holder launcher cleanup forced')
        except Exception as error:
            errors.append(str(error))
        for stream in (child.stdin, child.stdout):
            if stream is not None:
                stream.close()
        inspection['cleanup_errors'] = errors
        if errors:
            print('IMAGE_INSPECTION_CLOSEOUT_ERRORS ' + json.dumps(errors), file=sys.stderr)
        if errors and not failed:
            inspection['status'] = 'FAILED'
            raise cluster.ClusterError('IMAGE_INSPECTION_CLEANUP:' + ';'.join(errors))
    write_json(root / 'state.json', state)


def _finite(state, root, argv, env, guard, *, allow_route_not_found=False,
            container_args=None, separate_stderr=False):
    tag = 'management-' + str(len(state['launches']))
    owned_env = dict(env, NDNSF_DEPLOYMENT_ACTOR_ID=tag)
    launched = []
    def launch(command, **kwargs):
        child = subprocess.Popen(command, **kwargs)
        launched.append(child)
        return child
    command = (_container_command(container_args, argv, separate_session=False)
               if container_args else argv)
    launch_options = {'launcher': launch} if container_args else {}
    if container_args or separate_stderr:
        launch_options['separate_stderr'] = True
    try:
        # Apptainer's diagnostics must not enter native command readback.
        child, row = cluster._spawn(state, root, tag, 'management', command, owned_env,
                                    guard, **launch_options)
        if container_args:
            row['native_argv'] = argv
        while child.poll() is None:
            guard()
            time.sleep(0.05)
    finally:
        for pending in launched:
            _stop_container_launcher(pending)
    row['exit_code'] = child.returncode
    write_json(root / 'state.json', state)
    with Path(row['log']).open('rb') as stream:
        data = stream.read(1024 * 1024 + 1)
    if len(data) > 1024 * 1024:
        raise cluster.ClusterError('NATIVE_MANAGEMENT_LOG_TOO_LARGE')
    output = data.decode('utf-8')
    if not child.returncode:
        return output
    if allow_route_not_found and child.returncode == 6:
        if output.strip() == 'Route not found':
            return output
        if not output.strip() and 'stderr_log' in row:
            # nfdc emits this specific absence result on stderr with exit code 6.
            with Path(row['stderr_log']).open('rb') as stream:
                stderr = stream.read(1024 * 1024 + 1)
            if len(stderr) > 1024 * 1024:
                raise cluster.ClusterError('NATIVE_MANAGEMENT_LOG_TOO_LARGE')
            if b'Route not found' in stderr.splitlines():
                return 'Route not found\n'
    raise cluster.ClusterError('NATIVE_COMMAND_EXIT:' + str(child.returncode) + ':' + argv[0])


def _identity(config, actor, state, root, env, guard, container_args=None):
    executable = str(Path(config['release']['prefix']) / 'bin/ndnsf-identity-check')
    _finite(state, root, [executable, actor['credential_home'], actor['identity']], env, guard,
            container_args=container_args)


def _management_rows(output):
    return [dict(token.split('=', 1) for token in line.split() if '=' in token)
            for line in output.splitlines()]


def _bind_requester_edge(config, node, run, guard):
    edge = config['requester_edge']
    local = 'tcp4://' + node['nfd']['address'] + ':' + str(node['nfd']['port'])
    peer = re.compile(r'tcp4://' + re.escape(edge['peer_ipv4']) + r':[0-9]+')
    for _ in range(60):
        guard()
        faces = [row for row in _management_rows(run(['face', 'list']))
                 if row.get('local') == local and peer.fullmatch(row.get('remote', '')) and
                 row.get('faceid', '').isdigit() and int(row['faceid']) > 255]
        if len(faces) > 1:
            raise cluster.ClusterError('REQUESTER_EDGE_FACE_AMBIGUOUS')
        if faces:
            face = faces[0]
            break
        time.sleep(0.25)
    else:
        raise cluster.ClusterError('REQUESTER_EDGE_FACE_NOT_FOUND')

    requester = next(actor['identity'] for actor in config['actors']
                     if actor['kind'] == 'requester')
    providers = [actor['identity'] for actor in config['actors']
                 if actor['kind'] == 'provider' and actor.get('external')]
    prefixes = {_name(prefix, 'requester_edge.prefix'): prefix
                for prefix in (requester, config['network']['group'], *providers)}
    for expected, prefix in prefixes.items():
        run(['route', 'add', 'prefix', prefix, 'nexthop', face['faceid']])
        for attempt in range(_ROUTE_READBACK_ATTEMPTS):
            guard()
            rows = _management_rows(run(['route', 'show', 'prefix', prefix], allow_route_not_found=True))
            if any(row.get('nexthop') == face['faceid'] and
                   _name(row['prefix'], 'route.readback.prefix') == expected
                   for row in rows if 'prefix' in row):
                break
            if attempt + 1 == _ROUTE_READBACK_ATTEMPTS:
                raise cluster.ClusterError('REQUESTER_EDGE_ROUTE_READBACK_MISSING')
            time.sleep(_ROUTE_READBACK_INTERVAL)
    return dict(node=node['id'], face_id=int(face['faceid']), remote=face['remote'],
                local=face['local'], prefixes=list(prefixes.values()))


def _management(config, node, state, root, env, guard, container_args=None):
    executable = (str(Path(config['release']['prefix']) / 'bin/nfdc') if container_args else
                  shutil.which('nfdc'))
    if not executable:
        raise cluster.ClusterError('NATIVE_NFDC_UNAVAILABLE')

    def run(argv, **options):
        return _finite(state, root, [executable, *argv], env, guard,
                       container_args=container_args, **options)

    faces = {}
    for command in deployment_management_commands(config, node['id']):
        check = command.get('check')
        for attempt in range(_ROUTE_READBACK_ATTEMPTS if check == 'route' else 1):
            guard()
            options = {'allow_route_not_found': True} if check == 'route' else {}
            output = run(command['argv'], **options)
            if check != 'route' or output.strip() != 'Route not found':
                break
            if attempt + 1 == _ROUTE_READBACK_ATTEMPTS:
                raise cluster.ClusterError('NATIVE_ROUTE_READBACK_TIMEOUT')
            guard()
            time.sleep(_ROUTE_READBACK_INTERVAL)
        if check == 'strategy':
            cluster._require_group_multicast(output, command['prefix'])
        elif check in ('face', 'route'):
            rows = _management_rows(output)
            if check == 'face':
                identifiers = {row['faceid'] for row in rows
                               if row.get('remote') == command['remote'] and
                               row.get('faceid', '').isdigit()}
                if not identifiers:
                    raise cluster.ClusterError('NATIVE_ROUTE_FACE_READBACK_MISSING')
                faces[command['remote']] = identifiers
            else:
                expected = _name(command['prefix'], 'route.prefix')
                if not any(row.get('nexthop') in faces.get(command['remote'], set()) and
                           _name(row.get('prefix'), 'route.readback.prefix') == expected
                           for row in rows if 'prefix' in row):
                    raise cluster.ClusterError('NATIVE_ROUTE_READBACK_MISSING')
    if config.get('requester_edge', {}).get('node') == node['id']:
        state['requester_edge'] = _bind_requester_edge(config, node, run, guard)


def run_role(args):
    host_container = getattr(args, 'host_container', False)
    config = load_frozen(args.deployment, args.configuration_sha256, args.boot_id,
                         args.release_sha256, private_parent=False)
    actor = next((item for item in config['actors'] if item['id'] == args.actor), None)
    if args.actor and (actor is None or actor['external']):
        raise cluster.ClusterError('NATIVE_OWNED_ACTOR_REQUIRED')
    node_id = actor['node'] if actor else args.node
    node = next((item for item in config['nodes'] if item['id'] == node_id), None)
    if node is None or node['host'] not in (socket.gethostname(), socket.gethostname().split('.')[0]):
        raise cluster.ClusterError('NATIVE_ALLOCATION_NODE_MISMATCH')
    role_id = actor['id'] if actor else management_role_id(args.management, node_id)
    kind = actor['kind'] if actor else args.management
    phase_id = getattr(args, 'phase_id', None)
    if phase_id is not None:
        phase_id = _identifier(phase_id, 'phase_id')
    bindings = {'NDNSF_DEPLOYMENT_ACTOR_ID': role_id, 'NDNSF_DEPLOYMENT_BOOT_ID': args.boot_id,
                'NDNSF_DEPLOYMENT_CONFIG_SHA256': args.configuration_sha256}
    expected_bindings = dict(bindings)
    if host_container:
        # The allocation tags each bounded phase step with its phase id. Accept
        # the phase-tagged id as well as the plain role step id, whichever form
        # the caller used, without weakening the boot/config bindings.
        candidates = {management_role_id('step', role_id)}
        if phase_id:
            candidates.add(management_role_id('step', role_id + '.' + phase_id))
        observed_actor = os.environ.get('NDNSF_DEPLOYMENT_ACTOR_ID')
        if observed_actor not in candidates:
            raise cluster.ClusterError('NATIVE_ROLE_ENVIRONMENT_BINDING_MISMATCH:' + json.dumps(
                {'NDNSF_DEPLOYMENT_ACTOR_ID': dict(expected=sorted(candidates),
                                                    observed=observed_actor)}, sort_keys=True))
        expected_bindings['NDNSF_DEPLOYMENT_ACTOR_ID'] = observed_actor
    mismatches = {key: dict(expected=value, observed=os.environ.get(key))
                  for key, value in expected_bindings.items() if os.environ.get(key) != value}
    for key in ('SLURM_JOB_ID', 'SLURM_STEP_ID'):
        if not os.environ.get(key):
            mismatches[key] = dict(expected='allocated job/step', observed=os.environ.get(key))
    if mismatches:
        raise cluster.ClusterError('NATIVE_ROLE_ENVIRONMENT_BINDING_MISMATCH:' +
                                   json.dumps(mismatches, sort_keys=True))
    evidence = (args.deployment.parent / 'actors' / role_id if actor else
                args.deployment.parent / 'nodes' / node_id / kind)
    if phase_id:
        # A bounded benchmark phase or Repo incarnation owns its own runtime
        # root and receipt; re-entry on the shared role path is refused.
        evidence = evidence / 'phases' / phase_id
    root = evidence / 'runtime' / config['deployment_id']
    cluster._private_directory(root)
    receipt = evidence / 'receipt.json'
    with cluster._lock(root):
        if cluster._read_state(root) is not None:
            raise cluster.ClusterError('NATIVE_ROLE_ALREADY_ENTERED:' + str(root))
        state = {'schema': 'ndnsf-di-host-operation-v1', 'deployment_id': config['deployment_id'],
                 'boot_id': args.boot_id, 'configuration_sha256': args.configuration_sha256,
                 'release_sha256': args.release_sha256, 'evidence_root': str(root),
                 'role_id': role_id, 'role_kind': kind, 'node_id': node_id, 'host': socket.gethostname(),
                 'job_id': os.environ['SLURM_JOB_ID'], 'step_id': os.environ['SLURM_STEP_ID'],
                 'pid_namespace': os.readlink('/proc/self/ns/pid'), 'status': 'STARTING',
                 'readiness': 'UNVERIFIED', 'execution': 'STARTING', 'exit_code': None,
                 'failure': None, 'launches': [], 'diagnostic_logging': args.debug,
                 'runtime_timing': getattr(args, 'timing', False),
                 'host_container': host_container,
                 'started_at': time.time(), 'wall_seconds': 0}
        started = time.monotonic()
        container_children = []
        gguf_owner = None
        sample_proof = None
        next_sample = started
        deadline = started + args.timeout
        stopping = False
        ready = False
        next_cancel_check = started

        def terminate(signum, frame):
            nonlocal stopping
            stopping = True

        def guard():
            nonlocal stopping, next_cancel_check
            if stopping:
                raise KeyboardInterrupt('SIGTERM')
            now = time.monotonic()
            if now >= next_cancel_check:
                next_cancel_check = now + _CANCEL_CHECK_INTERVAL
                try:
                    cluster._cancelled(root, state)
                except cluster.ClusterError as error:
                    if str(error) != 'DEPLOYMENT_CANCELLED':
                        raise
                    stopping = True
                    raise KeyboardInterrupt('DEPLOYMENT_CANCELLED') from error
            if time.monotonic() >= deadline:
                raise cluster.ClusterError('NATIVE_ROLE_TIMEOUT:' + role_id)

        def save():
            state['wall_seconds'] = time.monotonic() - started
            write_json(root / 'state.json', state)
            return _receipt(state, receipt)

        def launch_native(argv, **kwargs):
            # The container launcher rebuilds the native environment. Preserve the
            # explicit, already validated filter until that second boundary.
            if args.debug and 'NDNSF_DI_DIAGNOSTIC_LOG_FILTER' in os.environ:
                env = kwargs['env']
                kwargs['env'] = dict(env, NDNSF_DI_DIAGNOSTIC_LOG_FILTER=env['NDN_LOG'])
            child = subprocess.Popen(_container_command(args, argv), **kwargs)
            container_children.append(child)
            expected = str(Path(argv[0]).resolve())
            while True:
                guard()
                match = _native_container_process(child, expected, bindings)
                if match:
                    proof, namespace_pid, namespace = match
                    row = state['launches'][-1]
                    row['proof'] = proof
                    row['namespace_proof'] = dict(proof, pid=namespace_pid, pgid=namespace_pid)
                    state['pid_namespace'] = namespace
                    return _ContainerChild(child, proof)
                if child.poll() is not None:
                    raise cluster.ClusterError('NATIVE_CONTAINER_CHILD_EXIT:' + role_id + ':' +
                                               str(child.returncode))
                time.sleep(0.02)

        handler = signal.signal(signal.SIGTERM, terminate)
        save()
        try:
            home = (Path(actor['credential_home']) if actor else
                    Path(config['storage']['state_root']) / config['deployment_id'] / (role_id + '-home'))
            cluster._private_directory(home)
            # The outer wrapper removes host loader overrides. These values
            # belong to the exact image, including its CUDA and NFD libraries.
            image_environment = ({key: os.environ[key] for key in ('PATH', 'LD_LIBRARY_PATH')
                                  if key in os.environ} if not host_container else {})
            env = cluster._environment(home, node['nfd']['socket'], role_id, state)
            if host_container:
                env.update({key: value for key, value in os.environ.items()
                            if key.startswith('SLURM_')})
            env.update(image_environment)
            visibility_owner = actor
            if host_container and actor and actor['resources']['gpu_devices']:
                visibility_owner = {'resources': {'gpu_devices':
                    [None] * config['platform']['slurm']['gpu']['count']}}
            state['gpu_visibility'] = step_visibility(visibility_owner)
            state['logical_devices'] = ['cuda:' + str(index) for index in
                                         range(len(actor['resources']['gpu_devices']))] if actor else []
            if actor:
                by_kind = {key: [] for key in ('controller', 'artifact-authority', 'requester', 'provider', 'repo')}
                by_kind[kind] = [actor]
                if not host_container:
                    _check_installed_files(config['release'],
                                           _read_json(Path(config['release']['manifest'])), by_kind)
                benchmark = None
                if config.get('operation') == 'repo-benchmark' and kind == 'requester':
                    # The frozen benchmark target is the declared Repo actor; the
                    # phase identity arrives from the allocation owner.
                    repo_actor = next((item for item in config['actors']
                                       if item['kind'] == 'repo' and not item['external']), None)
                    if repo_actor is None:
                        raise cluster.ClusterError('BENCHMARK_REPO_ACTOR_MISSING')
                    benchmark = dict(source=config['repo_benchmark']['source'],
                                     sha256=config['repo_benchmark']['sha256'],
                                     file_bytes=config['repo_benchmark']['bytes'],
                                     phase=os.environ.get('NDNSF_BENCHMARK_PHASE', 'write-read'),
                                     under_gdb=os.environ.get('NDNSF_BENCHMARK_UNDER_GDB') == '1',
                                     reference=os.environ.get('NDNSF_BENCHMARK_REFERENCE'),
                                     target=dict(
                                         repo_node=repo_actor['parameters'].get(
                                             'repo-node', repo_actor['identity']),
                                         provider_identity=repo_actor['identity'],
                                         service_prefix=config['network']['repo_service']))
                    for option in REPO_MANIFEST_BENCHMARK_OPTIONS:
                        if option in config['repo_benchmark']:
                            benchmark[option] = config['repo_benchmark'][option]
                argv, env = cluster._native_launch(config, actor, root, state,
                                                   visible_devices=state['gpu_visibility'],
                                                   repo_benchmark=benchmark)
                env.update(image_environment)
                if host_container:
                    env.update({key: value for key, value in os.environ.items()
                                if key.startswith('SLURM_')})
                    if kind == 'provider' and 'gguf_shard_source' in config['platform']:
                        scratch_mount = gguf_job_tmp()
                        staging = gguf_staging_inputs(config, actor)
                        owner = staging[0]
                        cluster._private_directory(owner.parent)
                        if owner.parent.stat().st_dev != Path('/tmp').stat().st_dev:
                            raise cluster.ClusterError('CONTAINER_GGUF_SCRATCH_MOUNT_MISMATCH')
                        # Claim a fresh directory. An existing role's data belongs
                        # to its original owner, including on a failed retry.
                        owner.mkdir(mode=0o700)
                        gguf_owner = owner
                        state['gguf_staging'] = dict(path=str(owner), scratch=scratch_mount,
                                                     status='STAGING',
                                                     freeBytes=shutil.disk_usage(owner).free)
                        if state['runtime_timing']:
                            memory = _gguf_slurm_memory()
                            state['gguf_staging']['memory'] = memory
                            limit = memory['cgroupLimitBytes']
                            if limit is not None and limit < memory['slurmAllocatedBytes']:
                                raise cluster.ClusterError('CONTAINER_GGUF_CGROUP_MEMORY_LIMIT')
                        save()

                        def run_staging(command, host_env):
                            stage_env = dict(host_env, **bindings)
                            # Keep the process-group owner's executable stable
                            # while Apptainer enters its native child.
                            launcher = ['/bin/sh', '-c', '"$@"; exit "$?"', 'gguf-staging']
                            return _finite(state, root, launcher + command, stage_env, guard,
                                           separate_stderr=True)

                        begin = time.monotonic()
                        material = stage_gguf_material(config, args, actor, evidence, home,
                                                       node['nfd']['socket'], staging, run_staging,
                                                       guard)
                        state['gguf_staging'].update(status='VERIFIED', receipts=material,
                                                     wallSeconds=time.monotonic() - begin)
                        save()
                    _inspect_container_install(args, config, by_kind, state, root, env, guard)
                if actor['resources']['gpu_devices']:
                    env.update({key: os.environ[key] for key in (
                        'SLURM_JOB_ID', 'SLURM_STEP_ID', 'SLURM_STEP_GPUS')})
                    allocation = load_gpu_allocation(args.deployment.parent / 'nodes' / node_id /
                                                     'gpu-allocation.json', args, config, node)
                    selected = gpu_slots(actor, allocation)
                    expected_uuids = [allocation['devices'][index]['uuid'] for index in selected]
                    if host_container:
                        state['gpu_visibility'] = ','.join(expected_uuids)
                    query = str(Path(config['release']['prefix']) / 'libexec/ndnsf-di/ndnsf-di-device-query')
                    output = _finite(state, root, [query, '--count', str(len(selected))], env, guard,
                                     container_args=args if host_container else None)
                    observed = read_gpu_probe(output, args, node,
                        role_id if host_container else state['launches'][-1]['id'],
                        len(selected), visibility=state['gpu_visibility'], step_id=os.environ['SLURM_STEP_ID'])
                    if [item['uuid'] for item in observed['devices']] != expected_uuids:
                        raise cluster.ClusterError('NATIVE_STEP_GPU_UUID_MISMATCH:' + role_id)
                    if host_container:
                        observed['query_launch_id'] = state['launches'][-1]['id']
                    state['gpu_admission'] = observed
                    save()
                _identity(config, actor, state, root, env, guard,
                           container_args=args if host_container else None)
            elif kind == 'nfdc':
                _management(config, node, state, root, env, guard,
                             container_args=args if host_container else None)
                state.update(readiness='MANAGEMENT_VERIFIED', execution='COMPLETE', exit_code=0)
            else:
                endpoint = Path(node['nfd']['socket'])
                if node['nfd']['mode'] != 'managed' or endpoint.exists() or endpoint.is_symlink():
                    raise cluster.ClusterError('NATIVE_NFD_SOCKET_NOT_OWNED')
                executable = (str(Path(config['release']['prefix']) / 'bin/nfd') if host_container
                              else shutil.which('nfd'))
                if not executable:
                    raise cluster.ClusterError('NATIVE_NFD_UNAVAILABLE')
                path = root / 'nfd.conf'
                path.write_text(cluster._nfd_config(node['nfd']['socket'], node['nfd']['port']))
                argv = [executable, '--config', str(path)]
            if kind != 'nfdc':
                launch_options = {'launcher': launch_native} if host_container else {}
                if actor and 'actor_log_root' in config['storage']:
                    log_root = (Path(config['storage']['actor_log_root']) / config['deployment_id'] /
                                args.boot_id / node_id / role_id)
                    if phase_id:
                        log_root = log_root / 'phases' / phase_id
                    cluster._private_directory(log_root)
                    launch_options['log_root'] = log_root
                child, row = cluster._spawn(state, root, role_id, kind, argv, env, guard,
                                            **launch_options)
                if gguf_owner is not None and state['runtime_timing']:
                    sample_proof = row['proof']
                    state['gguf_process_samples'] = dict(
                        file=str(root / 'gguf-provider-resources.jsonl'),
                        pid=sample_proof['pid'], startTicks=sample_proof['start_ticks'],
                        intervalSeconds=_GGUF_SAMPLE_INTERVAL, count=0, error=None)
                    if actor['resources']['gpu_devices']:
                        state['gguf_process_samples'].update(
                            gpuUuids=state['gpu_visibility'].split(','), gpuError=None)
            if kind == 'requester':
                state['requester'] = {'completion': 'RUNNING', 'exit_code': None}
                # Requester is a finite command, not a serving actor. Its native
                # contract reports completion by exit/statistics, without READY.
                state.update(status='REQUEST_RUNNING', readiness='FINITE_RUNNING', execution='RUNNING')
                save()
            while kind != 'nfdc':
                guard()
                code = child.poll()
                now = time.monotonic()
                if sample_proof and code is None and now >= next_sample:
                    _append_gguf_process_sample(state, sample_proof)
                    next_sample = now + _GGUF_SAMPLE_INTERVAL
                if kind == 'nfd' and not ready:
                    try:
                        info = Path(node['nfd']['socket']).lstat()
                    except FileNotFoundError:
                        info = None
                    if info and stat.S_ISSOCK(info.st_mode) and code is None:
                        row['socket'] = {'path': node['nfd']['socket'],
                                         'identity': [info.st_dev, info.st_ino, info.st_mtime_ns]}
                        ready = True
                        state['readiness'] = 'SOCKET_BOUND'
                elif actor and kind != 'requester' and not ready and code is None:
                    if cluster._ready(row, actor, state):
                        ready = True
                        state['readiness'] = 'NATIVE_READY'
                if ready and state['status'] == 'STARTING':
                    state.update(status='REQUEST_RUNNING' if kind == 'requester' else 'SERVICES_READY',
                                 execution='RUNNING')
                    save()
                if code is not None:
                    state['exit_code'] = code
                    if (actor and code == 0 and
                            cluster._provider_withdrawal_complete(actor, row)):
                        state.update(readiness='WITHDRAWN', execution='SERVICE_STOPPED')
                        save()
                        break
                    if kind != 'requester' or code != 0:
                        raise cluster.ClusterError('NATIVE_CHILD_EXIT:' + role_id + ':' + str(code))
                    if 'wan_generation' in config['requester'] and config.get('operation') != 'prepare':
                        destination = Path(config['requester']['wan_generation']['output_directory'])
                        output = cluster._wan_clip_path(config, root)
                        if output != destination:
                            state['wan_clip_archive'] = _archive_wan_clip(
                                output, destination, config['storage']['max_bytes'], guard)
                    state.update(readiness='FINITE_EXITED', execution='COMPLETE',
                                 requester={'completion': 'COMPLETE', 'exit_code': code})
                    break
                time.sleep(0.05)
        except (Exception, KeyboardInterrupt) as error:
            state['execution'] = 'INTERRUPTED' if stopping else 'FAILED'
            if state.get('gguf_staging', {}).get('status') == 'STAGING':
                # Preserve the fact that the terminal state was reached while
                # material transfer/reopen was still in progress.  The status
                # follows the run outcome for compatibility, but the boundary
                # and failure must remain visible to the next diagnostic.
                state['gguf_staging']['phase'] = 'STAGING'
                state['gguf_staging']['outcome'] = state['execution']
                state['gguf_staging']['status'] = state['execution']
            if not (stopping and ready and kind not in ('requester', 'nfdc')):
                state['failure'] = str(error) or type(error).__name__
            else:
                state['execution'] = 'SERVICE_STOPPED'
            save()  # Publish the failure/stop before potentially lengthy group cleanup.
        finally:
            signal.signal(signal.SIGTERM, signal.SIG_IGN)
            try:
                if sample_proof:
                    _append_gguf_process_sample(state, sample_proof)
                close_error = None
                cleanup_errors = []
                try:
                    cluster._close(state, root)
                except BaseException as error:
                    close_error = error
                    # Receipt I/O may fail before _close reaches the native
                    # process. Drain its verified group without another write.
                    if host_container:
                        for owned in state['launches']:
                            if owned['id'] == role_id and cluster._valid_intent(owned, state):
                                try:
                                    cluster._recover(owned)
                                    closed = cluster._stop_launch(owned)
                                    if closed['status'] != 'ZERO' or closed.get('forced'):
                                        cleanup_errors.append(closed)
                                except Exception as cleanup_error:
                                    cleanup_errors.append(str(cleanup_error))
                finally:
                    for launcher in container_children:
                        try:
                            closed = _stop_container_launcher(launcher)
                            terminal = next((item for item in state.get('cleanup', [])
                                             if item['id'] == role_id), None)
                            if terminal is not None:
                                terminal.setdefault('exitCode', closed['exitCode'])
                                if closed['forced']:
                                    terminal['forced'] = True
                        except Exception as cleanup_error:
                            cleanup_errors.append(str(cleanup_error))
                if close_error is not None or cleanup_errors:
                    print('NATIVE_ROLE_CLOSEOUT_ERRORS ' + json.dumps({
                        'state_error': str(close_error) if close_error else None,
                        'cleanup_errors': cleanup_errors}), file=sys.stderr)
                    if close_error is not None:
                        raise close_error
                    raise cluster.ClusterError('NATIVE_CONTAINER_LAUNCHER_CLEANUP_FAILED')
                if gguf_owner is not None and state['status'] == 'STOPPED':
                    shutil.rmtree(gguf_owner)
                    state['gguf_staging']['released'] = True
                terminal = next((item for item in state['cleanup'] if item['id'] == role_id), {})
                if state['exit_code'] is None:
                    state['exit_code'] = terminal.get('exitCode')
                if (state['execution'] == 'SERVICE_STOPPED' and
                        state['exit_code'] not in (0, -signal.SIGTERM, 128 + signal.SIGTERM)):
                    state.update(execution='FAILED', failure='NATIVE_ROLE_SHUTDOWN_EXIT:' +
                                 role_id + ':' + str(state['exit_code']))
                if ((kind == 'requester' and state['execution'] == 'COMPLETE') or
                        state['readiness'] == 'WITHDRAWN') and (
                        terminal.get('status') != 'ZERO' or terminal.get('forced')):
                    boundary = ('PROVIDER_WITHDRAWAL_GROUP_CLEANUP:' if kind == 'provider'
                                else 'REQUESTER_GROUP_CLEANUP:')
                    state.update(execution='FAILED', failure=boundary +
                                 terminal.get('status', 'UNKNOWN'))
                save()
            finally:
                signal.signal(signal.SIGTERM, handler)
        return _receipt(state, receipt)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--deployment', required=True, type=Path)
    parser.add_argument('--boot-id', required=True)
    parser.add_argument('--configuration-sha256', required=True)
    parser.add_argument('--release-sha256', required=True)
    role = parser.add_mutually_exclusive_group(required=True)
    role.add_argument('--actor')
    role.add_argument('--management', choices=('nfd', 'nfdc'))
    parser.add_argument('--node')
    parser.add_argument('--phase-id')
    parser.add_argument('--timeout', type=float, required=True)
    parser.add_argument('--debug', action='store_true')
    parser.add_argument('--timing', action='store_true')
    args = parser.parse_args(argv)
    if not math.isfinite(args.timeout) or args.timeout <= 0 or (args.management and not args.node):
        parser.error('finite positive timeout and management node are required')
    try:
        result = run_role(args)
    except (RuntimeError, ValueError, OSError) as error:
        parser.exit(1, str(error) + '\n')
    print(json.dumps(result, sort_keys=True))
    return 0 if result['status'] == 'STOPPED' and result['execution'] in ('COMPLETE', 'SERVICE_STOPPED') else 1


if __name__ == '__main__':
    raise SystemExit(main())
