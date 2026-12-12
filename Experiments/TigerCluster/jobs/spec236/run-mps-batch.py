#!/usr/bin/env python3
"""Validate a batch or run it inside one RTX 5000 Slurm allocation."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import uuid


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def read(path):
    return json.loads(path.read_text())


def write(path, value):
    with path.open('x') as stream:
        json.dump(value, stream, indent=2)
        stream.write('\n')


def file_digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def check_batch(paths, model_path):
    """Check the cross-round contract without reading large model or SIF files."""
    profiles = [read(path) for path in paths]
    first = profiles[0]
    ids, counts, outputs = set(), [], set()
    uneven_round = False
    reference_inputs = None
    reference_options = None
    for config in profiles:
        name = config['deployment_id']
        require(re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,127}', name) and name not in ids,
                'rounds require unique deployment identifiers')
        ids.add(name)
        platform = config['platform']
        require(config.get('operation', 'run') == 'run' and platform['kind'] == 'slurm-apptainer' and
                platform['slurm']['gpu'] == {'type': 'rtx_5000', 'count': 1} and
                'service_window_seconds' not in config and len(config['nodes']) == 1 and
                config['nodes'][0]['gpu_devices'] == ['allocated:0'],
                f'{name}: attach one RTX 5000 on one node')
        same_node = all(config['nodes'][0][key] == first['nodes'][0][key]
                        for key in ('id', 'host', 'cpus', 'gpu_devices'))
        require(same_node and all(config[key] == first[key] for key in ('release', 'platform', 'network')),
                f'{name}: the batch requires one release and node allocation')
        request = config['requester']
        source = request['catalog']['source']
        mode = 'source-cache' if model_path == 'cache' else 'stored'
        require(source == first['requester']['catalog']['source'] and
                request['model_input']['mode'] == mode and
                request['model_input'] == first['requester']['model_input'],
                f'{name}: the batch must share one frozen model and {mode} configuration')
        if model_path == 'cache':
            cache = Path(request['model_input']['source_directory'])
            require(Path('/project') in cache.parents and
                    not any(a['kind'] == 'repo' for a in config['actors']),
                    f'{name}: cache rounds require a persistent /project cache and no Repo actor')
        else:
            require(config['storage']['repo_root'] == first['storage']['repo_root'],
                    f'{name}: the batch requires one Repo')
        model = request['catalog']['model']
        require(re.search(r'(^|/)qwen3-4b($|[-/])', model['model_name'], re.IGNORECASE) and
                model.get('quantization_subtype') == 'weight_only_int4',
                f'{name}: the formal workload must be the frozen Qwen3-4B INT4 model')
        require(all(not actor.get('external', False) for actor in config['actors']),
                f'{name}: the allocation must own all actors')
        providers = [actor for actor in config['actors'] if actor['kind'] == 'provider']
        require(all(actor['parameters'].get('selection-provisioned') is True for actor in providers),
                f'{name}: all Providers must start without fixed roles')
        gpu_actors = [actor for actor in config['actors'] if actor['resources'].get('gpu_devices')]
        for actor in gpu_actors:
            resources, params = actor['resources'], actor['parameters']
            require(actor['kind'] == 'provider' and resources['gpu_devices'] == ['allocated:0'] and
                    resources.get('allow_sharing') is True and
                    type(resources.get('mps_active_thread_percentage')) is int and
                    0 < resources['mps_active_thread_percentage'] <= 100 and
                    type(params.get('limit-device-memory-mib')) is int and
                    params['limit-device-memory-mib'] > 0,
                    f'{name}: each CUDA Provider requires a bounded MPS share')
        require(2 <= len(providers) <= 4 and len(gpu_actors) >= 2 and
                sum(a['resources']['mps_active_thread_percentage'] for a in gpu_actors) <= 100,
                f'{name}: require 2–4 Providers and bounded CUDA shares')
        counts.append(len(providers))
        splitter = request['catalog']['splitter']
        layouts = splitter.get('layouts', [splitter])
        sizes = [{end - start for start, end in layout['layer_ranges']} for layout in layouts]
        uneven_round |= bool(sizes) and all(len(lengths) > 1 for lengths in sizes)
        turns = request['turns']
        require(len(turns) >= 2 and not request.get('request', {}).get('independent_requests') and
                request.get('conversation', {}).get('journal', {}).get('keys'),
                f'{name}: require cold/warm turns and checkpoint inputs for the native oracle')
        this_input, this_options = [], []
        for turn in turns:
            for key in ('output_file', 'checkpoint_output_file'):
                output = Path(turn[key])
                require(output.is_absolute(), f'{name}: turn paths must be absolute')
                output = output.resolve()
                require(output not in outputs and not output.exists(),
                        f'{name}: turn and checkpoint outputs must be fresh and distinct')
                outputs.add(output)
            require(all(Path(turn[key]).is_absolute() for key in ('input_file', 'options_file')),
                    f'{name}: turn paths must be absolute')
            this_input.append(file_digest(Path(turn['input_file'])))
            options = read(Path(turn['options_file']))
            # Every operation has its own generation ID even with identical model options.
            options.pop('generationId', None)
            this_options.append(options)
        require(reference_inputs is None or this_input == reference_inputs,
                f'{name}: comparisons require the same turn inputs')
        require(reference_options is None or this_options == reference_options,
                f'{name}: comparisons require the same generation options')
        reference_inputs = this_input
        reference_options = this_options
    require(counts == [2, 3, 4], 'provide the 2-, 3- and 4-Provider rounds in order')
    require(uneven_round, 'freeze at least one round with only uneven layer partitions')
    return profiles


def check_publication(path, first):
    """Allow the same allocation to publish when a 4B private handle does not yet exist."""
    handle = Path(first['requester']['model_input']['private_handle_file'])
    if path is None:
        require(handle.is_file(), 'provide the existing 4B handle or a publication profile')
        return None
    config = read(path)
    request = config['requester']
    profile = config['platform']
    require(config['operation'] == 'prepare' and request['model_input']['mode'] == 'publish-stored' and
            request['catalog']['source'] == first['requester']['catalog']['source'] and
            request['model_input']['private_handle_file'] == str(handle) and
            request['model_input']['repo_target'] == first['requester']['model_input']['repo_target'] and
            config['network'] == first['network'] and config['release'] == first['release'] and
            config['storage']['repo_root'] == first['storage']['repo_root'] and
            profile['sif_sha256'] == first['platform']['sif_sha256'] and
            profile['slurm']['gpu']['count'] == 0 and len(config['nodes']) == 1 and
            config['nodes'][0]['host'] == first['nodes'][0]['host'] and
            all(not a.get('external', False) and a['kind'] != 'provider' and
                not a['resources'].get('gpu_devices') for a in config['actors']) and
            re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,127}', config['deployment_id']),
            'publication must produce the exact frozen 4B handle without allocating GPU steps')
    return {'path': str(path), 'sha256': file_digest(path)}


def call(command, *, timeout=5, **kwargs):
    try:
        return subprocess.run(command, text=True, timeout=timeout, check=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kwargs).stdout
    except subprocess.CalledProcessError as error:
        raise RuntimeError(f'{command[0]} exited {error.returncode}: {error.stdout.strip()}') from error


def scheduler_job():
    job = os.environ.get('SLURM_JOB_ID', '')
    physical = os.environ.get('SLURM_JOB_GPUS', '')
    visible = os.environ.get('CUDA_VISIBLE_DEVICES', '')
    require(re.fullmatch(r'[0-9]+', job) and os.environ.get('SLURM_JOB_NUM_NODES') == '1' and
            re.fullmatch(r'(?:[0-9]+|GPU-[0-9a-fA-F-]{36})', physical) and
            re.fullmatch(r'(?:[0-9]+|GPU-[0-9a-fA-F-]{36})', visible),
            'one Slurm node and exactly one allocated, visible GPU are required')
    return job


def freeze_deployment(config, root, timeout, reviewed_inputs=None):
    root.mkdir(mode=0o700)
    if reviewed_inputs is not None:
        turns = config['requester']['turns']
        require(len(turns) == len(reviewed_inputs), 'turn count changed after the preflight')
        for index, (turn, reviewed) in enumerate(zip(turns, reviewed_inputs), start=1):
            for key in ('input_file', 'options_file'):
                source = Path(turn[key])
                destination = root / f'turn-{index}-{key}{source.suffix}'
                with source.open('rb') as original, destination.open('xb') as snapshot:
                    shutil.copyfileobj(original, snapshot)
                require(file_digest(destination) == reviewed[key],
                        f'turn {index} {key} changed after the preflight')
                turn[key] = str(destination)
    path = root / 'configuration.json'
    write(path, config)
    return argparse.Namespace(deployment=path, boot_id=uuid.uuid4().hex,
        configuration_sha256=hashlib.sha256(json.dumps(config, sort_keys=True,
                                                        separators=(',', ':')).encode()).hexdigest(),
        release_sha256=file_digest(Path(config['release']['manifest'])), timeout=timeout,
        debug=False, timing=True)


def probe_device(config, root, env, timeout):
    """Use the same contained CUDA UUID probe as the production allocation owner."""
    from ndnsf_distributed_inference.ops.allocation import _bound_arguments, step_arguments
    from ndnsf_distributed_inference.ops.container import management_role_id, read_gpu_probe

    node, = config['nodes']
    args = freeze_deployment(config, root, timeout)
    role_id = management_role_id('gpu-probe', node['id'])
    role = {'id': role_id, 'kind': 'gpu-probe', 'node': node['id']}
    step = [arg for arg in step_arguments(config, role) if arg != '--gres=none']
    command = step + ['--gpus-per-node=1', '--gpu-bind=none', sys.executable, '-I', '-m',
                      'ndnsf_distributed_inference.ops.container']
    command += _bound_arguments(args, timeout) + ['--management', 'gpu-probe', '--node', node['id']]
    output = call(command, timeout=timeout + 10, env=env)
    (root / 'gpu-probe.log').write_text(output)
    observed = read_gpu_probe(output, args, node, role_id, 1)
    gpu = observed['devices'][0]['uuid']
    for label in ('SLURM_JOB_GPUS', 'CUDA_VISIBLE_DEVICES'):
        selector = env.get(label, '')
        require(not selector.startswith('GPU-') or selector == gpu,
                f'{label} UUID does not match the native CUDA probe')
    rows = call(['nvidia-smi', '-i', gpu, '--query-gpu=uuid,name,memory.free',
                 '--format=csv,noheader,nounits']).splitlines()
    require(len(rows) == 1, 'GPU telemetry did not resolve one device')
    observed_gpu, name, free = [value.strip() for value in rows[0].split(',')]
    require(observed_gpu == gpu and 'RTX' in name and '5000' in name and free.isdecimal(),
            'allocated device is not the expected physical RTX 5000')
    return observed, int(free)


def control(command, env):
    return call(['nvidia-cuda-mps-control'], input=command + '\n', env=env)


def observe(gpu, env, evidence):
    states = call(['sinfo', '-N', '-h', '-n', env['SLURMD_NODENAME'], '-o', '%T']).splitlines()
    require(states and all(state.strip().lower() in ('allocated', 'mixed') for state in states),
            'Slurm node has ceased to be allocated/mixed')
    servers = control('get_server_list', env).split()
    require(all(pid.isdecimal() for pid in servers) and len(servers) <= 1,
            'unexpected MPS server list')
    connected = set()
    with evidence.open('a') as stream:
        memory = call(['nvidia-smi', '-i', gpu, '--query-gpu=memory.used,memory.free',
                       '--format=csv,noheader,nounits']).strip()
        require(re.fullmatch(r'[0-9]+,\s*[0-9]+', memory), 'GPU memory probe failed')
        stream.write(f'{time.time()} {gpu} used/free MiB {memory}\n')
        for pid in servers:
            state = control(f'get_server_status {pid}', env).strip()
            clients = control(f'get_client_list {pid}', env).strip()
            stream.write(f'{time.time()} {gpu} {pid} {state!r} {clients!r}\n')
            require(re.fullmatch(r'[0-9\s]*', clients) and
                    re.search(r'\b(ACTIVE|INITIALIZING)\b', state, re.IGNORECASE),
                    f'MPS server is unhealthy: {state}')
            connected.update(int(client) for client in clients.split())
    return connected


def supervised(command, env, log, gpu, evidence, timeout):
    deadline = time.monotonic() + timeout
    connected = set()
    with log.open('x') as stream:
        child = subprocess.Popen(command, env=env, stdout=stream, stderr=subprocess.STDOUT)
        try:
            while child.poll() is None:
                require(time.monotonic() < deadline, 'round exceeded its wall-time budget')
                connected.update(observe(gpu, env, evidence))
                time.sleep(1)
            require(child.returncode == 0, f'round process failed: {log}')
        finally:
            if child.poll() is None:
                child.terminate()
                # Reserve the end of the allocation for the existing owner to drain its steps.
                child.wait(timeout=90)
    return connected


def verify_execution(config, root):
    """Use the oracle-checked provider statistics to qualify the requested roster."""
    providers = [a for a in config['actors'] if a['kind'] == 'provider']
    executions = {}
    for actor in providers:
        actor_id = actor['id']
        default = root / 'actors' / actor_id / 'runtime' / config['deployment_id']
        path = Path(actor['parameters'].get('statistics-file',
                                           default / (actor_id + '-statistics.jsonl')))
        expected_device = 'cuda' if actor['resources']['gpu_devices'] else 'cpu'
        with path.open() as stream:
            for line in stream:
                row = json.loads(line)
                if row['type'] != 'request':
                    continue
                execution = row['finalExecutionEvidence']
                require(row['completionAdmitted'] and execution['realCompute'] == 'true' and
                        execution['executionCompleted'] == 'true' and
                        execution['device']['kind'] == expected_device,
                        f'{actor_id}: missing actual {expected_device} execution')
                executions.setdefault(row['requestId'], {})[actor_id] = row['role']
    require(len(executions) == len(config['requester']['turns']) and
            any(len(roles) == len(providers) for roles in executions.values()),
            'the frozen roster was not selected in any complete request')
    write(root / 'selected-providers.json', executions)


def run(paths, raw, review, output, setup_seconds, round_seconds):
    job = scheduler_job()
    env = os.environ.copy()
    require(env.get('SLURMD_NODENAME') == raw[0]['nodes'][0]['host'],
            'the batch must run on the frozen Slurm node')
    require(output.is_dir() and Path('/project') in output.parents and
            (output.stat().st_mode & 0o777) == 0o700,
            'use a private, existing /project evidence directory')
    attempt = output / ('job-' + job)
    attempt.mkdir(mode=0o700)
    write(attempt / 'review.json', review)
    try:
        run_attempt(paths, raw, review, attempt, job, env, setup_seconds, round_seconds)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError,
            KeyboardInterrupt) as error:
        if not (attempt / 'batch-result.json').exists():
            write(attempt / 'batch-result.json', {'job': job,
                                                 'firstFailure': str(error) or type(error).__name__,
                                                 'cleanupFailure': None})
        raise


def run_attempt(paths, raw, review, attempt, job, env, setup_seconds, round_seconds):
    from ndnsf_distributed_inference.ops.deployment_config import load_deployment
    from ndnsf_distributed_inference.ops.allocation import _bound_arguments

    mount = call(['findmnt', '-T', '/tmp', '-n', '-o', 'SOURCE,FSROOT,TARGET']).strip()
    (attempt / 'tmp-mount.txt').write_text(mount + '\n')
    source, fs_root, target = mount.split()
    mounted_root = Path(fs_root)
    job_roots = (Path(f'/scratch/{job}'), Path(f'/{job}'))
    require(source.startswith('/dev/') and target == '/tmp' and
            any(root == mounted_root or root in mounted_root.parents for root in job_roots),
            '/tmp is not backed by this job scratch')
    (attempt / 'tmp-space.txt').write_text(call(['df', '-h', '/tmp']))
    for key in list(env):
        if key.startswith('CUDA_MPS_'):
            del env[key]
    device, free = probe_device(load_deployment(paths[0]), attempt / 'pre-mps-device', env, 120)
    gpu = device['devices'][0]['uuid']
    write(attempt / 'device.json', {'job': job, 'gpu': gpu, 'initialFreeMiB': free,
                                    'nativeAllocation': device})
    for config in raw:
        reserved = sum(a['parameters']['limit-device-memory-mib'] for a in config['actors']
                       if a['resources'].get('gpu_devices'))
        require(reserved < free, 'the sum of client limits must leave free memory on the card')
    pipe = Path(tempfile.mkdtemp(prefix=f'ndnsf-mps-{job}-', dir='/tmp'))
    mps_log = pipe / 'log'
    env.update(CUDA_VISIBLE_DEVICES=gpu, CUDA_MPS_PIPE_DIRECTORY=str(pipe),
               NDNSF_MPS_GPU_UUID=gpu,
               CUDA_MPS_LOG_DIRECTORY=str(mps_log))
    event_log = attempt / 'mps-observations.log'
    failure = None
    pid_file = pipe / 'nvidia-cuda-mps-control.pid'
    daemon = None
    try:
        mps_log.mkdir()
        with (attempt / 'mps-daemon.log').open('x') as stream:
            daemon = subprocess.Popen(['nvidia-cuda-mps-control', '-f'], env=env, stdout=stream,
                                      stderr=subprocess.STDOUT)
        end = time.monotonic() + setup_seconds
        while not pid_file.exists():
            require(daemon.poll() is None and time.monotonic() < end, 'MPS daemon did not start')
            time.sleep(.2)
        work = review['profiles']
        if review['publication'] is not None:
            work = [review['publication'], *work]
        for reviewed in work:
            path = Path(reviewed['path'])
            require(daemon.poll() is None, 'owned MPS daemon exited')
            require(file_digest(path) == reviewed['sha256'],
                    'deployment configuration changed after the preflight')
            config = load_deployment(path)
            require(file_digest(path) == reviewed['sha256'],
                    'deployment configuration changed during admission')
            root = attempt / config['deployment_id']
            frozen = freeze_deployment(config, root, round_seconds, reviewed.get('inputs'))
            args = _bound_arguments(frozen, round_seconds)
            launch = [sys.executable, '-I', '-m']
            connected = supervised(launch + ['ndnsf_distributed_inference.ops.allocation'] + args,
                                   env, root / 'allocation.log', gpu, event_log,
                                   round_seconds + 90)
            receipt = read(root / 'allocation.json')
            require(receipt['job_id'] == job and receipt['status'] == 'STOPPED' and
                    receipt['execution'] == 'COMPLETE' and not receipt['failure'] and
                    not any(row.get('forced') or row['status'] != 'ZERO'
                            for row in receipt['cleanup']), 'allocation did not close cleanly')
            if config.get('operation') == 'prepare':
                handle = Path(config['requester']['model_input']['private_handle_file'])
                require(handle.is_file(), 'publication did not produce the required Repo handle')
                continue
            audits = [read(Path(path)) for path in receipt['host_audits']]
            gpu_roles = {a['id'] for a in config['actors'] if a['resources'].get('gpu_devices')}
            bound = {a['role_id']: a['native_process']['pid'] for a in audits
                     if a.get('role_id') in gpu_roles}
            require(gpu_roles == set(bound) and set(bound.values()) <= connected,
                    'could not link every CUDA Provider to this MPS server')
            write(root / 'mps-provider-pids.json', bound)
            supervised(launch + ['ndnsf_distributed_inference.ops.container'] + args +
                       ['--management', 'oracle', '--node', config['nodes'][0]['id'],
                        '--model-reference'], env, root / 'oracle.log', gpu, event_log,
                       round_seconds)
            verify_execution(config, root)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError,
            KeyboardInterrupt) as error:
        failure = str(error) or type(error).__name__
        raise
    finally:
        cleanup_error = None
        try:
            if daemon is not None and daemon.poll() is None and pid_file.exists():
                for server in control('get_server_list', env).split():
                    require(server.isdecimal() and
                            not control(f'get_client_list {server}', env).strip(),
                            'MPS still has live clients at closeout')
                control('quit', env)
            if daemon is not None:
                require(daemon.wait(timeout=15) == 0, 'owned MPS daemon exited unsuccessfully')
        except (OSError, RuntimeError, subprocess.SubprocessError) as error:
            cleanup_error = str(error)
            try:
                if daemon.poll() is None:
                    daemon.terminate()
                    daemon.wait(timeout=10)
            except (OSError, subprocess.SubprocessError) as stop_error:
                cleanup_error += f'\nMPS termination failed: {stop_error}'
        try:
            if mps_log.is_dir():
                shutil.copytree(mps_log, attempt / 'mps-logs')
            if cleanup_error is None:
                shutil.rmtree(pipe)
        except OSError as error:
            cleanup_error = f'{cleanup_error}\n{error}' if cleanup_error else str(error)
        finally:
            write(attempt / 'batch-result.json', {'job': job, 'firstFailure': failure,
                                                 'cleanupFailure': cleanup_error})
        if failure is None:
            require(not cleanup_error, cleanup_error)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('check', 'run'))
    parser.add_argument('profiles', nargs=3, type=Path)
    parser.add_argument('--review', required=True, type=Path)
    parser.add_argument('--model-path', choices=('cache', 'repo'), default='cache')
    parser.add_argument('--publish-profile', type=Path)
    parser.add_argument('--evidence', type=Path)
    parser.add_argument('--setup-seconds', type=int, default=20)
    parser.add_argument('--round-seconds', type=int, default=600)
    args = parser.parse_args()
    require(0 < args.setup_seconds <= 60 and 0 < args.round_seconds <= 3600,
            'setup and round timeouts must be bounded')
    paths = [path.resolve(strict=True) for path in args.profiles]
    os.umask(0o077)
    require(args.model_path == 'repo' or args.publish_profile is None,
            'Repo publication requires explicit --model-path repo')
    from ndnsf_distributed_inference.ops.deployment_config import load_deployment

    publish = args.publish_profile.resolve(strict=True) if args.publish_profile else None
    # Use the same Ops validator as the allocation before issuing a review.
    # Keep the raw inputs for cross-round checks and byte-for-byte review binding.
    inputs = paths + ([publish] if publish else [])
    digests = {path: file_digest(path) for path in inputs}
    for path in inputs:
        load_deployment(path)
    profiles = check_batch(paths, args.model_path)
    publication = None
    cache_marker = None
    if args.model_path == 'repo':
        publication = check_publication(publish, profiles[0])
    else:
        request = profiles[0]['requester']
        model_input = request['model_input']
        source = request['catalog']['source']
        marker_path = Path(model_input['source_directory']) / 'cache-identity.json'
        marker = read(marker_path)
        cache_marker = file_digest(marker_path)
        require(marker.get('schema') == 'ndnsf-di-model-source-cache-v1' and
                marker.get('sourceDigest') == source['digest'] and
                marker.get('initializerDigest') == source['initializer_digest'] and
                marker.get('assetManifestDigest') == source['model_manifest_digest'] and
                model_input['source_namespace'] == 'sha256:' + cache_marker,
                'the cache marker does not bind the frozen graph, weights and asset manifest')
    review = {'launcherSha256': file_digest(Path(__file__).resolve()),
              'profiles': [{'path': str(path), 'sha256': file_digest(path),
                            'inputs': [{key: file_digest(Path(turn[key]))
                                        for key in ('input_file', 'options_file')}
                                       for turn in config['requester']['turns']]}
                           for path, config in zip(paths, profiles)],
              'publication': publication, 'modelPath': args.model_path, 'cacheMarkerSha256': cache_marker,
              'gpuCount': 1, 'providerCounts': [2, 3, 4],
              'setupSeconds': args.setup_seconds, 'roundSeconds': args.round_seconds}
    require(all(file_digest(path) == digest for path, digest in digests.items()),
            'deployment configuration changed during preflight')
    if args.mode == 'check':
        write(args.review, review)
        print(json.dumps(review))
        return
    require(read(args.review) == review, 'launcher, profiles or frozen turn inputs differ from review')
    require(args.evidence is not None, 'run requires an evidence directory')

    def terminate(signum, frame):
        raise KeyboardInterrupt(f'batch received signal {signum}')

    signal.signal(signal.SIGTERM, terminate)
    run(paths, profiles, review, args.evidence.resolve(), args.setup_seconds, args.round_seconds)


if __name__ == '__main__':
    main()
