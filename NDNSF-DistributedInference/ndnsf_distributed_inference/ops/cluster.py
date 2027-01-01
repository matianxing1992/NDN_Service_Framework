"""Local deployment processes; native programs own authorization and inference."""
from __future__ import annotations

import contextlib
from collections import deque
from copy import deepcopy
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import stat
import subprocess
import sys
import time
import uuid

from .deployment_config import (REPO_BENCHMARK_AUTHENTICATION, REPO_BENCHMARK_FILE_SIZES,
                                REPO_MANIFEST_BENCHMARK_OPTIONS, REPO_MANIFEST_SERVER_OPTIONS,
                                _identifier, _object, _read_json, _string, _name, _digest_file,
                                actor_file_keyring, invalid_repo_manifest_benchmark_option,
                                is_split_wan_host,
                                load_deployment, provider_cache_path,
                                provider_recipient_map, wan_component_files)
from .processes import process_identity, owned_state, stop_owned, write_json


_PROCESS_IDENTITY_CAPTURE_SECONDS = 2
_WARMUP_REQUESTER_ID = 'requester-warmup'


class ClusterError(RuntimeError):
    pass


def _locator(path):
    """Stopping needs the state location, even if runtime/model inputs disappeared."""
    source = Path(path).resolve(strict=True)
    raw = _object(_read_json(source), 'deployment')
    if raw.get('schema') != 'ndnsf-di-deployment-v1':
        raise ClusterError('unsupported deployment schema')
    name = _identifier(raw.get('deployment_id'), 'deployment_id')
    root = _string(_object(raw.get('storage'), 'storage').get('state_root'), 'storage.state_root')
    return source, (source.parent / root).resolve() / name


def _read_state(root):
    path = root / 'state.json'
    if not path.exists():
        return None
    info = path.lstat()
    if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or
            stat.S_IMODE(info.st_mode) != 0o600):
        raise ClusterError('operation record must be an owned private regular file')
    state = _object(_read_json(path), 'operation')
    if (state.get('schema') not in ('ndnsf-di-host-operation-v1', 'ndnsf-di-slurm-operation-v1') or
            state.get('deployment_id') != root.name or not isinstance(state.get('launches'), list) or
            any(not isinstance(row, dict) for row in state['launches']) or
            not isinstance(state.get('status'), str) or not isinstance(state.get('boot_id'), str) or
            not isinstance(state.get('configuration_sha256'), str) or
            not isinstance(state.get('evidence_root'), str)):
        raise ClusterError('invalid operation record')
    return state


def _private_directory(path):
    missing = []
    cursor = path
    while not cursor.exists():
        if cursor.is_symlink():
            raise ClusterError('operation directory must not use symlinks')
        missing.append(cursor)
        cursor = cursor.parent
    for parent in (cursor, *cursor.parents):
        info = parent.lstat()
        if (not stat.S_ISDIR(info.st_mode) or info.st_uid not in (0, os.getuid()) or
                (info.st_mode & 0o022 and not info.st_mode & stat.S_ISVTX)):
            raise ClusterError('operation directory has an untrusted ancestor: ' + str(parent))
    for directory in reversed(missing):
        try:
            directory.mkdir(mode=0o700)
        except FileExistsError:
            info = directory.lstat()
            if (not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or
                    stat.S_IMODE(info.st_mode) != 0o700):
                raise ClusterError('operation directory changed during creation')
    if path.resolve() != path:
        raise ClusterError('operation directory must not use symlinks')
    info = path.lstat()
    if (not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or
            stat.S_IMODE(info.st_mode) != 0o700):
        raise ClusterError('operation directory must be owned and mode 0700: ' + str(path))
    for parent in path.parents:
        info = parent.lstat()
        if (info.st_uid not in (0, os.getuid()) or
                (info.st_mode & 0o022 and not info.st_mode & stat.S_ISVTX)):
            raise ClusterError('operation directory has an untrusted ancestor: ' + str(parent))


def _operation_active(root, state):
    proof = state.get('manager')
    if not isinstance(proof, dict):
        return False
    try:
        actual = process_identity(proof['pid'])
        if not actual or actual['state'] == 'Z' or any(
                actual[key] != proof[key] for key in ('pid', 'uid', 'start_ticks', 'exe')):
            return False
        descriptor = os.open(str(root / '.lock'), os.O_RDONLY | os.O_NOFOLLOW)
        try:
            try:
                fcntl.flock(descriptor, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                return True
            return False
        finally:
            os.close(descriptor)
    except (OSError, ValueError, KeyError):
        return False


def _snapshot(state, root=None):
    if state is None:
        return {'status': 'ABSENT', 'processes': []}
    if state['schema'] == 'ndnsf-di-slurm-operation-v1':
        from .slurm import snapshot
        return snapshot(state)
    rows = []
    for row in state['launches']:
        valid = _valid_intent(row, state)
        actual = owned_state(row.get('proof')) if valid and row.get('proof') else 'UNKNOWN'
        if valid and actual == 'EXITED' and _withdrawal_matches(row, row.get('withdrawal')):
            actual = 'WITHDRAWN'
        elif valid and actual == 'EXITED' and _operator_stop_complete(row):
            actual = 'OPERATOR_STOPPED'
        if valid and row.get('spawn_failed') and not row.get('proof'):
            actual = 'EXITED'
        rows.append({'id': row.get('id', 'UNKNOWN'), 'kind': row.get('kind', 'UNKNOWN'), 'state': actual})
    status = state['status']
    services = [row for row in rows if row['kind'] != 'requester']
    if state.get('needs_closeout') or any(row['state'] == 'UNKNOWN' for row in rows):
        status = 'UNKNOWN'
    elif status in ('STARTING', 'SERVICES_READY', 'REQUEST_RUNNING', 'STOPPING') and (
            root is None or not _operation_active(root, state)):
        status = 'UNKNOWN'
    elif status == 'COMPLETE' and any(row['state'] not in ('RUNNING', 'WITHDRAWN', 'OPERATOR_STOPPED')
                                      for row in services):
        status = 'DEGRADED'
    if state.get('facility'):
        if state['facility'].get('status') == 'UNKNOWN':
            status = 'UNKNOWN'
        elif status == 'STOPPED' and not state.get('failure') and state.get('execution') == 'COMPLETE':
            status = 'COMPLETE'
    if status == 'STOPPED' and not state.get('failure') and state.get('execution') == 'PREPARED':
        status = 'PREPARED'
    result = {'schema': state['schema'], 'deployment_id': state['deployment_id'],
            'boot_id': state['boot_id'], 'status': status, 'processes': rows,
            'operation_stage': state['status'],
            'execution': state.get('execution'), 'facility': state.get('facility'),
            'requester': state.get('requester'), 'evidence_root': state['evidence_root'],
            'external_references': state.get('external_references', []),
            'diagnostic_logging': state.get('diagnostic_logging', False),
            'runtime_timing': state.get('runtime_timing', False),
            'failure': state.get('failure'), 'failure_boundary': state.get('failure_boundary'),
            'cleanup': state.get('cleanup')}
    if state.get('performance_only'):
        result['performance_only'] = True
    if 'warmup' in state:
        result['warmup'] = state['warmup']
    return result


@contextlib.contextmanager
def _lock(root):
    descriptor = os.open(str(root / '.lock'), os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    try:
        info = os.fstat(descriptor)
        if info.st_uid != os.getuid() or not stat.S_ISREG(info.st_mode) or info.st_mode & 0o077:
            raise ClusterError('unsafe deployment lock')
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ClusterError('DEPLOYMENT_BUSY: another up/down owns the operation')
        yield
    finally:
        os.close(descriptor)


def _diagnostic_log_filter():
    mask = os.environ.get('NDNSF_DI_DIAGNOSTIC_LOG_FILTER')
    if mask is not None and (not mask or len(mask) > 4096 or
                             any(ord(c) < 33 or ord(c) > 126 for c in mask)):
        raise ClusterError('invalid NDNSF_DI_DIAGNOSTIC_LOG_FILTER')
    return mask


def _environment(home, socket, actor_id, state):
    # Avoid development overrides or credentials from the invoking shell.
    env = {key: value for key, value in os.environ.items()
           if key in ('LANG', 'LC_ALL', 'TZ', 'NDNSF_DI_MAX_GRANT_TTL_MS')}
    env.update(PATH='/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin',
               HOME=str(home), NDN_CLIENT_TRANSPORT='unix://' + str(socket),
               NDN_CLIENT_PIB='pib-sqlite3:' + str(Path(home) / '.ndn'),
               NDN_CLIENT_TPM='tpm-file:',
               NDN_LOG='*=DEBUG' if state.get('diagnostic_logging') else '*=NONE',
               NDNSF_DEPLOYMENT_ACTOR_ID=actor_id,
               NDNSF_DEPLOYMENT_BOOT_ID=state['boot_id'],
               NDNSF_DEPLOYMENT_CONFIG_SHA256=state['configuration_sha256'])
    if state.get('diagnostic_logging'):
        # Explicit diagnostic mode may narrow logs to the boundary under study.
        env['NDNSF_SPEC192_REPO_OPERATION_TRACE'] = '1'
        mask = _diagnostic_log_filter()
        if mask is not None:
            env['NDN_LOG'] = mask
    if 'release_sha256' in state:
        env['NDNSF_DEPLOYMENT_RELEASE_SHA256'] = state['release_sha256']
    if state.get('performance_only'):
        env['NDNSF_DI_PERFORMANCE_ONLY'] = '1'
    if state.get('runtime_timing'):
        env.update(NDNSF_DI_RUNTIME_TIMING='1', NDNSF_PHASE_TIMING='1', NDNSF_CONTROL_TIMING='1',
                   NDNSF_HYBRID_CRYPTO_TIMING='1', NDNSF_TIMELINE_TRACE_SAMPLE_RATE='1')
        if not state.get('diagnostic_logging'):
            env['NDN_LOG'] = ('*=NONE:ndnsf.di.RuntimeEvidence=WARN:'
                              'ndn_service_framework.TimelineTrace=WARN:'
                              'ndn_service_framework.ServiceProvider=WARN')
    return env


def _valid_intent(row, state):
    try:
        expected = {'NDNSF_DEPLOYMENT_ACTOR_ID': _identifier(row['id'], 'actor.id'),
                    'NDNSF_DEPLOYMENT_BOOT_ID': state['boot_id'],
                    'NDNSF_DEPLOYMENT_CONFIG_SHA256': state['configuration_sha256']}
        if row['bindings'] != expected or not Path(row['expected_exe']).is_absolute():
            return False
        proof = row.get('proof')
        return not proof or (proof.get('bindings') == expected and proof.get('exe') == row['expected_exe'])
    except (ValueError, KeyError, TypeError, AttributeError):
        return False


def _wan_clip_path(config, directory):
    """Keep the native clip commit local to the Slurm Requester step."""
    destination = Path(config['requester']['wan_generation']['output_directory'])
    if config['platform']['kind'] != 'slurm-apptainer' or Path('/tmp') in destination.parents:
        return destination
    scope = hashlib.sha256(os.fsencode(directory)).hexdigest()
    return Path(config['storage']['scratch_root']) / 'wan-clips' / scope / 'clip'


def _native_launch(config, actor, directory, state, *, visible_devices=None, repo_benchmark=None):
    """Translate only maintained native CLI/config inputs, never model task placement."""
    prefix = Path(config['release']['prefix']) / 'bin'
    network, security = config['network'], config['security']
    controller = next(a['identity'] for a in config['actors'] if a['kind'] == 'controller')
    node = next(n for n in config['nodes'] if n['id'] == actor['node'])
    env = _environment(actor['credential_home'], node['nfd']['socket'], actor['id'], state)
    if config['platform']['kind'] in ('host', 'minindn'):
        # Select the checked release before an executable's configured global RUNPATH.
        env['LD_LIBRARY_PATH'] = str(prefix.parent / 'lib')
    if config['platform']['kind'] == 'minindn':
        # The network namespaces share /etc. Persist SVS counters across boots of this deployment.
        root = Path(config['storage']['state_root']) / config['deployment_id']
        env['NDNSF_CONFIG'] = str(root / 'ndnsf.conf')
    keyring = actor_file_keyring(config, actor)
    if keyring:
        env['NDNSF_FILE_KEYRING'] = keyring
    env['NDNSF_CONTROLLER_CERT_FILE'] = security['controller_certificate']
    if 'controller_min_version' in security:
        env['NDNSF_CONTROLLER_MIN_VERSION'] = security['controller_min_version']
    cpus = str(actor['resources']['cpus'])
    env.update(OMP_NUM_THREADS=cpus, OPENBLAS_NUM_THREADS=cpus, MKL_NUM_THREADS=cpus,
               CUDA_DEVICE_ORDER='PCI_BUS_ID',
               CUDA_VISIBLE_DEVICES=(','.join(actor['resources']['gpu_devices'])
                                     if visible_devices is None else visible_devices))
    kind = actor['kind']
    if (kind in ('repo', 'requester') and state.get('runtime_timing') and
            (repo_benchmark is not None or config.get('operation') == 'repo-benchmark')):
        env['NDNSF_REPO_SOURCE_TIMING'] = '1'
    params = dict(actor.get('parameters', {}))
    periodic = params.pop('core-svs-periodic-sync-ms', None)
    if periodic is not None:
        env['NDNSF_SVS_PERIODIC_SYNC_MS'] = str(periodic)
    # A short revalidation period lets a qualification run observe a Controller-side revocation inside
    # a bounded window instead of waiting for a status to near its expiry.
    revalidation = config.get('requester', {}).get('request', {}).get(
        'policy_revalidation_period_ms')
    # A rollover fixture has to let the Provider notice a revocation while the Requester keeps using
    # its cached policy, so each role may carry its own revalidation period.
    if kind in ('requester', 'provider'):
        role_period = security.get(kind + '_policy_revalidation_period_ms')
        if role_period is not None:
            revalidation = role_period
    if revalidation is not None and kind in ('requester', 'provider'):
        env['NDNSF_POLICY_REVALIDATION_PERIOD_MS'] = str(revalidation)
    if kind in ('requester', 'provider'):
        maximum_lease = security.get(kind + '_policy_max_lease_ms',
                                     security.get('controller_policy_max_lease_ms',
                                                  security.get('controller_policy_lease_ms', 60000)))
        env['NDNSF_CONTROLLER_POLICY_MAX_LEASE_MS'] = str(maximum_lease)
        env['NDNSF_CONTROLLER_POLICY_CLOCK_SKEW_MS'] = str(
            security.get('controller_policy_clock_skew_ms', 250))
    if kind == 'controller':
        env['NDNSF_CONTROLLER_GENERATION_STATE'] = str(
            Path(actor['credential_home']) / '.ndn' / 'controller-generation.state')
        for key in ('controller_recovery_checkpoint', 'controller_recovery_import_sha256',
                    'controller_recovery_import_witness_sha256'):
            if key in security:
                env['NDNSF_' + key.upper()] = security[key]
        if security.get('controller_recovery_bootstrap', False):
            env['NDNSF_CONTROLLER_RECOVERY_BOOTSTRAP'] = '1'
        if 'controller_policy_lease_ms' in security:
            env['NDNSF_CONTROLLER_POLICY_LEASE_MS'] = str(security['controller_policy_lease_ms'])
        if params.get('signer-handoff-file'):
            env['NDNSF_CONTROLLER_HANDOFF'] = params['signer-handoff-file']
        argv = [str(prefix / 'App_ServiceController'), '--controller-prefix', actor['identity'],
                '--no-demo-identities', '--policy-file', security['controller_policy'],
                '--trust-schema', security['trust_schema']]
        # A run-scoped revocation is the qualification trigger for a real rollover; it is declared
        # per controller actor and forwarded only when configured.
        for option in ('revoke-trigger-file', 'revoke-kind', 'revoke-identity', 'revoke-service',
                       'revoke-attribute'):
            value = params.get(option)
            if value is None:
                continue
            argv += ['--' + option, str(value)]
    elif kind in ('requester', 'artifact-authority'):
        native = dict(config['requester' if kind == 'requester' else 'artifact_authority'])
        if kind == 'requester' and 'large_data_ims_limit' in native.get('limits', {}):
            env['NDNSF_REQUEST_LARGE_IMS_LIMIT'] = str(native['limits']['large_data_ims_limit'])
        # The native applications require their schema marker in the written config.
        native.setdefault('schema', 'ndnsf-di-native-requester-v1'
                          if kind == 'requester' else 'ndnsf-di-native-authority-v1')
        source_cache = kind == 'requester' and native.get('model_input', {}).get('mode') == 'source-cache'
        if source_cache:
            model_input = native.pop('model_input')
            native['cache_compatibility'] = {
                'enabled': True, 'source_namespace': model_input['source_namespace'],
                'source_directory': model_input['source_directory']}
        if kind == 'requester' and native.get('model_input', {}).get('mode') in ('source', 'publish-stored'):
            for key in ('preparation_state_file', 'private_handle_file'):
                _private_directory(Path(native['model_input'][key]).parent)
        if (kind == 'requester' and config.get('operation') not in
                ('prepare', 'repo-benchmark')):
            if state.get('performance_only'):
                native = deepcopy(native)
                native.pop('statistics_file', None)
                native.pop('oracle', None)
                for turn in native.get('turns', []):
                    turn.pop('checkpoint_output_file', None)
                native.get('conversation', {}).pop('checkpoint_output_file', None)
            else:
                native.setdefault('statistics_file', str(directory / (actor['id'] + '-statistics.jsonl')))
            # Native output and checkpoint parents are private request state, so
            # they are created with the same 0700 contract the readiness checks
            # enforce instead of the caller's umask.
            for turn in native.get('turns', []):
                for key in ('output_file', 'checkpoint_output_file'):
                    if key in turn:
                        _private_directory(Path(turn[key]).parent)
            checkpoint = native.get('conversation', {}).get('checkpoint_output_file')
            if checkpoint:
                _private_directory(Path(checkpoint).parent)
            if 'wan_generation' in native:
                destination = Path(native['wan_generation']['output_directory'])
                _private_directory(destination.parent)
                output = _wan_clip_path(config, directory)
                if output != destination and (destination.exists() or destination.is_symlink()):
                    raise ClusterError('WAN_CLIP_ARCHIVE_DESTINATION_EXISTS:' + str(destination))
                _private_directory(output.parent)
                native['wan_generation'] = dict(native['wan_generation'], output_directory=str(output))
                for component_path, component, _ in wan_component_files(native):
                    if not source_cache and component['model_input']['mode'] == 'source':
                        for key in ('preparation_state_file', 'private_handle_file'):
                            path = component_path.parent / component['model_input'][key]
                            _private_directory(path.parent)
        path = directory / (actor['id'] + '.json')
        write_json(path, native)
        program = 'DI_NativeRequester' if kind == 'requester' else 'DI_NativeArtifactAuthority'
        argv = [str(prefix / program), '--config', str(path)]
        if source_cache and 'wan_generation' not in native:
            # Existing native compatibility form keeps planning, grants and
            # execution in C++; only model transport changes to local files.
            argv += ['--input', native['turns'][0]['input_file'],
                     '--output', native['turns'][0]['output_file']]
        if kind == 'requester' and config.get('operation') in ('prepare', 'cache-prepare'):
            argv.append('--prepare-only')
    elif kind == 'repo':
        requester = config['requester']
        target = requester.get('model_input', {}).get('repo_target',
                 requester.get('model_repository', {}))
        repo_node = actor.get('parameters', {}).get('repo-node', actor['identity'])
        if 'repo-node' not in actor.get('parameters', {}) and target and _name(
                target['provider_identity'], 'repo.provider_identity') == _name(
                actor['identity'], 'actor.identity'):
            repo_node = target['repo_node']
        argv = [str(prefix / 'DistributedRepoServer'), '--repo-node', repo_node,
                '--database', str(Path(config['storage']['repo_root']) / (actor['id'] + '.sqlite')),
                '--group-prefix', network['group'], '--provider-identity', actor['identity'],
                '--authority-identity', controller, '--trust-schema', security['trust_schema'],
                '--service-prefix', network['repo_service']]
        if 'request-timeout-ms' in actor.get('parameters', {}):
            argv += ['--request-timeout-ms', str(actor['parameters']['request-timeout-ms'])]
        for option in ('cache-bytes', 'large-object-threshold-bytes', *REPO_MANIFEST_SERVER_OPTIONS):
            if option in params:
                argv += ['--' + option, str(params[option])]
        # Bound the standalone Repo default to its assigned CPU budget.
        handlers = params.get('handler-threads', min(5, actor['resources']['cpus']))
        env['NDNSF_HANDLER_THREADS'] = str(handlers)
    else:
        if 'core-work-timeout-ms' in params:
            env['NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS'] = str(params.pop('core-work-timeout-ms'))
        if not {'grant-authority-public-key', 'recipient-key-map'} <= params.keys():
            raise ClusterError('Provider requires grant-authority-public-key and recipient-key-map')
        env['SPEC181_GRANT_AUTHORITY_PUBLIC_KEY'] = params.pop('grant-authority-public-key')
        recipient = provider_recipient_map(params.pop('recipient-key-map'), actor['identity'])
        path = directory / (actor['id'] + '-recipient.json')
        write_json(path, recipient)
        env['SPEC181_PROVIDER_RECIPIENT_KEY_MAP'] = str(path)
        params.setdefault('artifact-cache-dir', provider_cache_path(
            config['storage']['cache_root'], actor['identity']))
        if state.get('performance_only'):
            params.pop('statistics-file', None)
        else:
            params.setdefault('statistics-file', str(directory / (actor['id'] + '-statistics.jsonl')))
        if params.pop('capture-ort-profiles', False):
            env['NDNSF_DI_ORT_PROFILE_PREFIX'] = str(directory / (actor['id'] + '-ort-profile'))
        if params.pop('cuda-compact-cublas-workspace', False):
            env['CUBLAS_WORKSPACE_CONFIG'] = ':16:8'
        argv = [str(prefix / 'di-native-provider'), '--serve', '--provider', actor['identity'],
                '--group', network['group'], '--controller', controller,
                '--service', network['service'], '--trust-schema', security['trust_schema']]
        if not params.get('selection-provisioned'):
            argv += ['--plan', config['model']['plan'], '--manifest', config['model']['manifest'],
                     '--tokenizer-json', config['model']['tokenizer']]
        if 'repo_service' in network:
            argv += ['--repo-service', network['repo_service']]
            repos = [a['identity'] for a in config['actors'] if a['kind'] == 'repo']
            if len(repos) == 1:
                argv += ['--repo-probe-provider', repos[0]]
        if params.get('enable-segment-manifest') is False:
            params.pop('enable-segment-manifest')
            argv.append('--disable-segment-manifest')
        for key, value in sorted(params.items()):
            if type(value) is bool:
                if value:
                    argv.append('--' + key)
            else:
                argv += ['--' + key, str(value)]
        # CUDA renumbers the selected visible physical devices from zero.
        # The native V3 offer and runner contract uses this local namespace.
        for index in range(len(actor['resources']['gpu_devices'])):
            argv += ['--offer-device', 'cuda:' + str(index)]
    if kind == 'requester' and repo_benchmark is not None:
        target = repo_benchmark.get('target') or config['requester']['model_input']['repo_target']
        argv = [str(prefix / 'ndnsf-repo-file-benchmark'),
                '--group-prefix', network['group'], '--user-identity', actor['identity'],
                '--controller-identity', controller,
                '--controller-certificate', security['controller_certificate'],
                '--trust-schema', security['trust_schema'],
                '--repo-node', target['repo_node'],
                '--provider-identity', target['provider_identity'],
                '--service-prefix', target['service_prefix'],
                '--expected-sha256', repo_benchmark['sha256'],
                '--report', str(directory / 'repo-file-statistics.jsonl')]
        phase = repo_benchmark.get('phase', 'write-read')
        # The allocation plan names read-first/read-repeat; the binary exposes
        # one read phase whose staging is bound by the plan.
        binary_phase = 'read' if phase.startswith('read') else phase
        if binary_phase != 'write-read':
            argv += ['--phase', binary_phase, '--reference', repo_benchmark['reference']]
        if binary_phase != 'read':
            argv += ['--source', repo_benchmark['source']]
        if 'file_bytes' in repo_benchmark:
            argv += ['--file-bytes', str(repo_benchmark['file_bytes'])]
        argv += ['--authentication', REPO_BENCHMARK_AUTHENTICATION]
        if 'signing_certificate' in repo_benchmark:
            argv += ['--signing-certificate', repo_benchmark['signing_certificate']]
        for option, (_, phase_limit) in REPO_MANIFEST_BENCHMARK_OPTIONS.items():
            if option in repo_benchmark and (phase_limit in (None, binary_phase) or
                                             binary_phase == 'write-read'):
                argv += ['--' + option, repo_benchmark[option]]
    return argv, env


def _warmup_requester_launch(config, actor, directory, state):
    requester = config['requester']
    warmup = directory / 'warmup'
    _private_directory(warmup)
    first = requester['turns'][0]
    options = _object(_read_json(Path(first['options_file'])), 'warmup options')
    options.pop('generation_id', None)
    options['generationId'] = uuid.uuid4().hex
    options_path = warmup / 'options.json'
    write_json(options_path, options)
    turn = dict(first, options_file=str(options_path),
                output_file=str(warmup / 'output.json'),
                checkpoint_output_file=str(warmup / 'checkpoint.json'))
    conversation = dict(requester['conversation'])
    conversation['journal'] = dict(conversation['journal'], state_root=str(warmup / 'journal'))
    conversation['turn'] = dict(conversation['turn'], conversation_id=uuid.uuid4().hex)
    conversation.pop('checkpoint_output_file', None)
    warm_requester = dict(requester, turns=[turn], conversation=conversation,
                          statistics_file=str(warmup / 'requester-statistics.jsonl'))
    argv, env = _native_launch(dict(config, requester=warm_requester), actor, warmup, state)
    env['NDNSF_DEPLOYMENT_ACTOR_ID'] = _WARMUP_REQUESTER_ID
    return dict(actor, id=_WARMUP_REQUESTER_ID), argv, env


def _attest_advice_requester(state, proof):
    """Publish only the exec-checked requester PID and start time to the host helper."""
    directory = "/tmp/ndnsf-advice-" + state["configuration_sha256"]
    if os.geteuid() != 0 or proof["uid"] != 0 or proof["exe"] != state["advice_executable"]:
        raise ClusterError("unverified advisory requester")
    try:
        folder = os.open(directory, os.O_DIRECTORY | os.O_NOFOLLOW | os.O_RDONLY)
    except FileNotFoundError:
        return  # helper absent, analytical placement remains available
    try:
        info = os.fstat(folder)
        if info.st_uid == 0 or stat.S_IMODE(info.st_mode) != 0o700:
            raise ClusterError("invalid placement advice directory")
        with open("/proc/" + str(proof["pid"]) + "/exe", "rb") as live, open(proof["exe"], "rb") as installed:
            if (not os.path.samestat(os.fstat(live.fileno()), os.fstat(installed.fileno())) or
                    os.fstat(installed.fileno()).st_uid != 0 or
                    os.fstat(installed.fileno()).st_mode & 0o022):
                raise ClusterError("untrusted requester executable")
            live_path = Path("/proc/self/fd") / str(live.fileno())
            if _digest_file(live_path) != _digest_file(Path(proof["exe"])):
                raise ClusterError("changed requester executable")
        record = dict(pid=proof["pid"], start=proof["start_ticks"], boot=state["boot_id"])
        file = os.open("requester", os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_WRONLY,
                       0o400, dir_fd=folder)
        with os.fdopen(file, "w") as output:
            json.dump(record, output)
            output.flush()
            os.fchmod(file, 0o444)
    finally:
        os.close(folder)


def _spawn(state, root, actor_id, kind, argv, env, guard, *, launcher=None,
           network_namespace=None, cpu_affinity=None, separate_stderr=False, log_root=None):
    log_directory = Path(state['evidence_root']) if log_root is None else log_root
    row = {'id': actor_id, 'kind': kind, 'argv': argv, 'expected_exe': str(Path(argv[0]).resolve()),
           'bindings': {key: env[key] for key in (
               'NDNSF_DEPLOYMENT_ACTOR_ID', 'NDNSF_DEPLOYMENT_BOOT_ID',
               'NDNSF_DEPLOYMENT_CONFIG_SHA256')},
           'log': str(log_directory / (actor_id + '.log'))}
    if separate_stderr:
        row['stderr_log'] = str(log_directory / (actor_id + '.stderr.log'))
    state['launches'].append(row)
    write_json(root / 'state.json', state)  # durable launch intent precedes Popen
    with contextlib.ExitStack() as streams:
        try:
            mode = 'wb' if log_root is None else 'xb'
            log = streams.enter_context(open(row['log'], mode))
            stderr = (streams.enter_context(open(row['stderr_log'], mode)) if separate_stderr
                      else subprocess.STDOUT)
        except OSError:
            row['spawn_failed'] = True
            write_json(root / 'state.json', state)
            raise
        try:
            guard()
        except BaseException:
            row['spawn_failed'] = True  # Popen has not been called.
            write_json(root / 'state.json', state)
            raise
        try:
            command = argv if cpu_affinity is None else [
                '/usr/bin/taskset', '-c', ','.join(map(str, cpu_affinity)), *argv]
            if state.get('performance_only') and kind == 'requester':
                row['started_steady_ns'] = time.monotonic_ns()
            child = (launcher or subprocess.Popen)(command, stdin=subprocess.DEVNULL, stdout=log,
                                     stderr=stderr, env=env, start_new_session=True)
        except OSError:
            row['spawn_failed'] = True
            write_json(root / 'state.json', state)
            raise
        capture_deadline = time.monotonic() + _PROCESS_IDENTITY_CAPTURE_SECONDS
        while True:
            guard()
            try:
                proof = process_identity(child.pid)
            except (OSError, ValueError, IndexError, UnicodeError):
                proof = None
            if proof and proof['state'] == 'Z':
                # Popen proved this child successfully exec'd this program. Keep its
                # kernel start identity while it is still our unreaped zombie.
                proof.update(exe=row['expected_exe'], bindings=row['bindings'])
            if (proof and proof.get('exe') == row['expected_exe'] and
                    proof.get('bindings') == row['bindings'] and
                    owned_state(proof) in ('RUNNING', 'EXITED')):
                row['proof'] = proof
                if network_namespace is not None:
                    try:
                        actual = os.readlink('/proc/' + str(child.pid) + '/ns/net')
                    except FileNotFoundError:
                        # A successfully exec'd child can exit before namespace
                        # admission. Preserve its exit boundary and owned proof;
                        # never invent a namespace for the already dead actor.
                        status = child.poll()
                        if status is not None:
                            raise ClusterError('native process exited before network namespace admission: ' +
                                               actor_id + ':' + str(status)) from None
                        raise
                    if actual != network_namespace:
                        raise ClusterError('native process network namespace mismatch: ' + actor_id)
                    row['network_namespace'] = actual
                if cpu_affinity is not None:
                    actual_cpus = sorted(os.sched_getaffinity(child.pid))
                    if actual_cpus != cpu_affinity:
                        raise ClusterError('native process CPU placement mismatch: ' + actor_id)
                    row['cpu_affinity'] = actual_cpus
                if kind == "requester" and "advice_executable" in state:
                    _attest_advice_requester(state, proof)
                write_json(root / 'state.json', state)
                return child, row
            if time.monotonic() >= capture_deadline:
                raise ClusterError('cannot capture native process identity: ' + actor_id)
            time.sleep(0.01)


def _recover(row):
    """Recover an interrupted launch only from its exact executable/launch binding."""
    if row.get('proof') or row.get('spawn_failed'):
        return
    matches = []
    for path in Path('/proc').iterdir():
        try:
            if not path.name.isdigit() or path.stat().st_uid != os.getuid():
                continue
            actual = process_identity(int(path.name))
        except (OSError, ValueError, UnicodeError):
            continue
        if (actual and actual['exe'] == row['expected_exe'] and
                actual['bindings'] == row['bindings'] and actual['pgid'] == actual['pid']):
            matches.append(actual)
    if len(matches) == 1:
        row['proof'] = matches[0]


def _provider_stop_grace(row):
    grace = row.get('stop_grace_ms')
    if row.get('kind') == 'provider' and grace is not None:
        if type(grace) is not int or not 0 < grace <= 615000:
            raise ValueError('invalid native Provider stop grace')
        return grace / 1000
    return None


def _stop_launch(row):
    if row.get('kind') == 'repo':
        # The native Repo allows ten seconds to drain owner tokens after shutdown starts.
        return stop_owned(row.get('proof'), term_seconds=15)
    grace = _provider_stop_grace(row)
    if grace is not None:
        return stop_owned(row.get('proof'), term_seconds=grace)
    return stop_owned(row.get('proof'))


def _cache_lease_directory(config):
    """Return the lease directory for a source-cache deployment, if any."""
    model_input = config.get('requester', {}).get('model_input', {})
    if model_input.get('mode') != 'source-cache':
        return None
    namespace = model_input.get('source_namespace')
    if not isinstance(namespace, str) or not namespace.startswith('sha256:') or len(namespace) != 71:
        raise ClusterError('MODEL_CACHE_LEASE_NAMESPACE_INVALID')
    # source_directory names one entry; leases and other entries live beside it.
    return Path(model_input['source_directory']).parent / 'leases', namespace[7:]


def _cache_lease_alive(path):
    try:
        record = json.loads(path.read_text())
        pid = record.get('pid')
        if type(pid) is not int or pid <= 0:
            return False
        os.kill(pid, 0)
        return True
    except (OSError, ValueError, json.JSONDecodeError):
        return False


def _acquire_cache_lease(config, root):
    location = _cache_lease_directory(config)
    if location is None:
        return None
    directory, entry = location
    directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    path = directory / (entry + '.lease')
    if path.exists():
        if _cache_lease_alive(path):
            raise ClusterError('MODEL_CACHE_LEASE_HELD:' + path.name)
        path.unlink()
    now = time.time()
    write_json(path, dict(schema='ndnsf-di-model-cache-lease-v1',
                          entryId='sha256:' + entry, owner=str(root), pid=os.getpid(),
                          acquiredAt=now, updatedAt=now))
    return path


def _release_cache_lease(state):
    path = state.get('cache_lease')
    if not path:
        return
    try:
        Path(path).unlink(missing_ok=True)
    except OSError:
        pass
    state.pop('cache_lease', None)


def _close(state, root, facility=None):
    # Providers may still be saving committed state. Keep their Repo, authority
    # and transport dependencies available while they drain.
    stop_priority = {'requester': 0, 'provider': 1, 'nfd': 3}
    launches = sorted(reversed(state['launches']),
                      key=lambda row: stop_priority.get(row.get('kind'), 2))
    actor_ids = [row.get('id', 'UNKNOWN') for row in launches]
    previous = {row.get('id'): row for row in (state.get('cleanup') or [])
                if isinstance(row, dict) and row.get('id') in actor_ids}
    cleanup_by_id = dict(previous)
    state.update(status='STOPPING', manager=process_identity(os.getpid()),
                 cleanup=[cleanup_by_id[key] for key in actor_ids if key in cleanup_by_id])
    write_json(root / 'state.json', state)
    for row in launches:
        try:
            if not _valid_intent(row, state):
                result = {'status': 'UNKNOWN', 'error': 'launch binding does not match this operation'}
            else:
                _recover(row)
                result = ({'status': 'ZERO'} if row.get('spawn_failed') and not row.get('proof')
                          else _stop_launch(row))
        except (OSError, ValueError, KeyError) as error:
            result = {'status': 'UNKNOWN', 'error': str(error)}
        actor_id = row.get('id', 'UNKNOWN')
        old = previous.get(actor_id, {})
        if old.get('forced'):
            result['forced'] = True
        for key in ('exitCode', 'reaped'):
            if key not in result and key in old:
                result[key] = old[key]
        request_key = 'warmup' if (actor_id == _WARMUP_REQUESTER_ID and 'warmup' in state) else 'requester'
        requester = state.get(request_key) or {}
        if (row.get('kind') == 'requester' and result['status'] == 'ZERO' and
                result.get('exitCode') is None and type(requester.get('exit_code')) is int and
                row.get('proof') and requester.get('pid') == row['proof']['pid']):
            # Popen.poll() already reaped this launch. A later group cleanup can only
            # observe its absence; retain the owner's actual wait status, including signals.
            result['exitCode'] = requester['exit_code']
        record = dict(result, id=actor_id)
        cleanup_by_id[actor_id] = record
        state['cleanup'] = [cleanup_by_id[key] for key in actor_ids if key in cleanup_by_id]
        requester = state.get(request_key)
        if (row.get('kind') == 'requester' and isinstance(requester, dict) and
                requester.get('completion') == 'RUNNING'):
            requester.update(completion='INTERRUPTED', cleanup=dict(record),
                             exit_code=record.get('exitCode'))
        if row.get('kind') in ('nfd', 'transport') and result['status'] == 'ZERO' and row.get('socket'):
            path = Path(row['socket']['path'])
            try:
                info = path.lstat()
                if stat.S_ISSOCK(info.st_mode) and [info.st_dev, info.st_ino, info.st_mtime_ns] == row['socket']['identity']:
                    path.unlink()
            except FileNotFoundError:
                pass
            except OSError as error:
                record.update(status='UNKNOWN', error=str(error))
        write_json(root / 'state.json', state)
    facility_closed = True
    if state.get('facility'):
        from .minindn import close_facility
        facility_closed = (facility.close() if facility is not None
                           else close_facility(state, root))
    state['status'] = ('STOPPED' if facility_closed and all(
        r['status'] == 'ZERO' for r in state['cleanup']) else 'UNKNOWN')
    _release_cache_lease(state)
    write_json(root / 'state.json', state)
    return _snapshot(state, root)


def _ready(row, actor, state):
    path = Path(row['log'])
    with path.open('rb') as stream:
        raw = stream.read(1024 * 1024 + 1)
    if len(raw) > 1024 * 1024:
        raise ClusterError('readiness log exceeds 1 MiB: ' + actor['id'])
    for line in raw.splitlines():
        if actor['kind'] in ('controller', 'repo'):
            marker = (b'NDNSF_CONTROLLER_READY identity=' if actor['kind'] == 'controller'
                      else b'NDNSF_REPO_READY identity=')
            if line.startswith(marker):
                return _name(line[len(marker):].decode(), 'readiness.identity') == _name(
                    actor['identity'], 'actor.identity')
        elif line.startswith(b'{') and len(line) <= 4096:
            try:
                item = json.loads(line)
            except (ValueError, UnicodeError):
                continue
            if item.get('event') != 'NDNSF_DEPLOYMENT_READY':
                continue
            valid = (item.get('actor_id') == actor['id'] and item.get('boot_id') == state['boot_id'] and
                    item.get('config_sha256') == state['configuration_sha256'] and
                    type(item.get('pid')) is int and
                    item['pid'] == row.get('namespace_proof', row['proof'])['pid'] and
                    bool(item.get('native_boot_id')) and
                    _name(item.get('identity'), 'readiness.identity') == _name(actor['identity'], 'actor.identity'))
            if valid:
                grace = item.get('stop_grace_ms')
                if grace is not None:
                    if type(grace) is not int or not 0 < grace <= 615000:
                        return False
                    row['stop_grace_ms'] = grace
                row['native_boot_id'] = item['native_boot_id']
                row['native_identity'] = actor['identity']
            return valid
    return False


def _withdrawal_matches(row, item):
    """Observe a native terminal event; this does not decide or authorize a handoff."""
    if row.get('kind') != 'provider' or not isinstance(item, dict):
        return False
    try:
        operation = item.get('withdrawal_id')
        return (item.get('event') == 'NDNSF_DEPLOYMENT_WITHDRAWN' and
                item.get('actor_id') == row['id'] and
                item.get('boot_id') == row['bindings']['NDNSF_DEPLOYMENT_BOOT_ID'] and
                item.get('config_sha256') == row['bindings']['NDNSF_DEPLOYMENT_CONFIG_SHA256'] and
                type(item.get('pid')) is int and
                item['pid'] == row.get('namespace_proof', row['proof'])['pid'] and
                bool(row.get('native_boot_id')) and
                item.get('native_boot_id') == row['native_boot_id'] and
                _name(item.get('identity'), 'withdrawal.identity') ==
                _name(row['native_identity'], 'native.identity') and
                isinstance(operation, str) and 0 < len(operation) <= 128 and
                _identifier(operation, 'withdrawal.id') == operation)
    except (KeyError, TypeError, ValueError):
        return False


def _provider_withdrawal_complete(actor, row):
    if actor['kind'] != 'provider' or row.get('native_identity') != actor['identity']:
        return False
    if _withdrawal_matches(row, row.get('withdrawal')):
        return True
    try:
        with Path(row['log']).open('rb') as stream:
            limit = 1024 * 1024
            offset = max(0, stream.seek(0, os.SEEK_END) - limit)
            stream.seek(max(0, offset - 1))
            partial = offset > 0 and stream.read(1) != b'\n'
            raw = stream.read(limit)
            if partial:
                # The terminal event is near EOF. Reject a truncated first line.
                raw = raw.partition(b'\n')[2]
    except OSError:
        return False
    for line in raw.splitlines():
        if not line.startswith(b'{') or len(line) > 4096:
            continue
        try:
            item = json.loads(line)
        except (ValueError, UnicodeError):
            continue
        if _withdrawal_matches(row, item):
            row['withdrawal'] = item
            return True
    return False


def _provider_stop_request(row):
    return {'actor_id': row['id'], 'bindings': row['bindings'], 'proof': row['proof']}


def _operator_stop_complete(row):
    """A process-management receipt is distinct from a native KV withdrawal."""
    stop = row.get('operator_stop', {})
    if not isinstance(stop, dict) or not isinstance(stop.get('result', {}), dict):
        return False
    result = stop.get('result', {})
    return (row.get('kind') == 'provider' and bool(row.get('proof')) and
            stop.get('request') == _provider_stop_request(row) and
            result.get('status') == 'ZERO' and result.get('forced') is False and
            type(result.get('exitCode')) is int and result['exitCode'] == 0)


def _provider_stop_path(root, state, actor_id):
    return root / ('stop-provider-' + state['boot_id'] + '-' + actor_id + '.json')


def _consume_provider_stops(root, state, children):
    if state['status'] != 'REQUEST_RUNNING':
        return
    for actor, child, row in children:
        if actor['kind'] != 'provider' or _operator_stop_complete(row):
            continue
        path = _provider_stop_path(root, state, actor['id'])
        try:
            info = path.lstat()
        except FileNotFoundError:
            continue
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or
                info.st_mode & 0o777 != 0o600 or info.st_size > 4096):
            raise ClusterError('unsafe Provider stop request')
        request = _read_json(path)
        if (not _valid_intent(row, state) or not row.get('proof') or
                request != _provider_stop_request(row)):
            raise ClusterError('Provider stop request binding mismatch')
        if child.poll() is not None or owned_state(row['proof']) != 'RUNNING':
            raise ClusterError('Provider exited before operator stop:' + actor['id'])
        row['operator_stop'] = {'request': request}
        write_json(root / 'state.json', state)
        result = _stop_launch(row)
        row['operator_stop']['result'] = result
        state.setdefault('cleanup', []).append(dict(result, id=actor['id']))
        write_json(root / 'state.json', state)
        if not _operator_stop_complete(row):
            raise ClusterError('Provider operator stop failed:' + actor['id'])


def _check_running(children):
    for actor, child, row in children:
        if actor['kind'] != 'requester' and child.poll() is not None:
            if actor['kind'] == 'transport' and row.get('serving') and child.returncode == 0:
                continue
            if child.returncode == 0 and (_provider_withdrawal_complete(actor, row) or
                                          _operator_stop_complete(row)):
                continue
            raise ClusterError('CHILD_EXIT:' + actor['id'] + ':' + str(child.returncode))


def _cancelled(root, state):
    path = root / 'cancel.json'
    if path.exists() and _read_json(path).get('boot_id') == state['boot_id']:
        raise ClusterError('DEPLOYMENT_CANCELLED')


def _nfd_config(socket, port, *, performance_only=False, cs_max_packets=0):
    if any(char in str(socket) for char in ('"', '\\', '\n', '\r')):
        raise ClusterError('NFD socket contains unsupported configuration characters')
    # Diagnostic only: the generated configuration logs nothing, which makes "the forwarder never saw it"
    # indistinguishable from "the forwarder does not log". Set NDNSF_NFD_DEBUG=1 to record Interests.
    import os as _os
    level = 'DEBUG' if not performance_only and _os.environ.get('NDNSF_NFD_DEBUG') == '1' else 'NONE'
    return (f'general {{}}\nlog {{ default_level {level} }}\n'
            f'tables {{ cs_max_packets {cs_max_packets} }}\n'
            f'face_system {{ unix {{ path "{socket}" }} '
            f'tcp {{ listen yes port {port} enable_v4 yes enable_v6 no }} '
            f'udp {{ listen yes port {port} enable_v4 yes enable_v6 no mcast no }} }}\n'
            'authorizations { authorize {\ncertfile any\nprivileges {\n'
            'faces\nfib\nstrategy-choice\ncs\n}\n} }\n'
            'rib { localhost_security { trust-anchor { type any } } }\n')


def _configure_group_strategy(nfdc, env, config, directory, deadline, guard, *, node=None):
    """Configure our NFD's shared group; external forwarders are only inspected."""
    group = config['network']['group']
    multicast = '/localhost/nfd/strategy/multicast'
    commands = []
    if (node or config['nodes'][0])['nfd']['mode'] == 'managed':
        commands.append(['strategy', 'set', 'prefix', group, 'strategy', multicast])
    commands.append(['strategy', 'list'])
    records = []
    for command in commands:
        guard()
        result = subprocess.run([nfdc, *command], env=env, stdin=subprocess.DEVNULL,
                                capture_output=True,
                                timeout=min(5, max(0.01, deadline - time.monotonic())))
        records.append({'arguments': command, 'exit_code': result.returncode,
                        'stdout': result.stdout.decode('utf-8', errors='replace'),
                        'stderr': result.stderr.decode('utf-8', errors='replace')})
        write_json(directory / 'group-forwarding.json', {'commands': records})
        guard()
        if result.returncode:
            raise ClusterError('NFD_GROUP_STRATEGY_COMMAND_FAILED')
    _require_group_multicast(records[-1]['stdout'], group)


def _require_group_multicast(stdout, group):
    from ndn.encoding import Component, Name

    group_name = Name.from_str(group)
    multicast = '/localhost/nfd/strategy/multicast'
    multicast_name = Name.from_str(multicast)
    choices = []
    try:
        for line in stdout.splitlines():
            fields = dict(token.split('=', 1) for token in line.split())
            if set(fields) != {'prefix', 'strategy'}:
                raise ValueError('invalid strategy choice row')
            prefix = Name.from_str(fields['prefix'])
            strategy = Name.from_str(fields['strategy'])
            is_multicast = (strategy == multicast_name or
                            (len(strategy) == len(multicast_name) + 1 and
                             strategy[:-1] == multicast_name and
                             Component.get_type(strategy[-1]) == Component.TYPE_VERSION))
            choices.append((prefix, is_multicast))
        ancestors = [(prefix, valid) for prefix, valid in choices
                     if Name.is_prefix(prefix, group_name)]
        effective = max(ancestors, key=lambda row: len(row[0]))[1] if ancestors else False
        descendants_valid = all(valid for prefix, valid in choices
                                if Name.is_prefix(group_name, prefix))
    except (ValueError, IndexError, TypeError, KeyError):
        raise ClusterError('NFD_GROUP_STRATEGY_READBACK_INVALID')
    if not effective or not descendants_valid:
        raise ClusterError('NFD_GROUP_MULTICAST_REQUIRED:' + group)


def _check_budget(config):
    """Monitor declared storage roots; never remove data to satisfy the budget."""
    used, seen = 0, set()
    for key, value in config['storage'].items():
        if key == 'max_bytes':
            continue
        root = Path(value)
        if not root.exists():
            continue

        def failed(error):
            # An assembly directory can be retired after its parent was scanned.
            if not isinstance(error, FileNotFoundError):
                raise error

        for parent, _, files in os.walk(root, followlinks=False, onerror=failed):
            for name in files:
                try:
                    info = (Path(parent) / name).lstat()
                except FileNotFoundError:
                    continue
                identity = info.st_dev, info.st_ino
                if stat.S_ISREG(info.st_mode) and identity not in seen:
                    used += info.st_size
                    seen.add(identity)
    if used > config['storage']['max_bytes']:
        raise ClusterError('STORAGE_BUDGET_EXCEEDED:' + str(used))
    return used


def _inspect_trust_resources(config, timeout):
    from .trust_resources import admit_resources, inspect_resources

    schema = config['security']['trust_schema']
    command = [str(Path(config['release']['prefix']) / 'bin/ndnsf-identity-check'),
               '--trust-resources', schema]
    env = {key: value for key, value in os.environ.items() if key in ('LANG', 'LC_ALL', 'TZ', 'NDNSF_DI_MAX_GRANT_TTL_MS')}
    env.update(PATH='/usr/local/bin:/usr/bin:/bin', NDN_LOG='*=NONE')
    resources, proof = inspect_resources(command, schema, env, timeout)
    try:
        admit_resources(config, resources)
    except (RuntimeError, ValueError, OSError) as error:
        error.trust_resource_proof = proof
        raise
    return proof


def _host_preflight(config):
    nodes = config['nodes']
    if any(node['cpus'] > len(os.sched_getaffinity(0)) for node in nodes):
        raise ClusterError('configured node CPUs exceed this process allocation')
    if config['platform'].get('forwarder') != 'fast' and (
            not shutil.which('nfdc') or (any(n['nfd']['mode'] == 'managed' for n in nodes)
                                        and not shutil.which('nfd'))):
        raise ClusterError('required nfd/nfdc executable is unavailable')
    if any(actor['id'] == 'nfd.' + node['id'] for actor in config['actors'] for node in nodes):
        raise ClusterError('actor ID conflicts with the managed NFD ID')
    for actor in config['actors']:
        if actor['external'] or actor['kind'] != 'provider':
            continue
        if not {'grant-authority-public-key', 'recipient-key-map'} <= actor['parameters'].keys():
            raise ClusterError('Provider requires grant-authority-public-key and recipient-key-map')
        if ('cuda' in actor['parameters'].get('offer-backend', '').lower() and
                not actor['resources']['gpu_devices']):
            raise ClusterError('CUDA Provider has no declared GPU device')
    configured_devices = {device for node in nodes for device in node['gpu_devices']}
    if configured_devices:
        probe = subprocess.run(['nvidia-smi', '--query-gpu=index,uuid', '--format=csv,noheader'],
                               stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=10)
        if probe.returncode:
            raise ClusterError('host GPU visibility probe failed')
        devices = {value.strip() for line in probe.stdout.splitlines() for value in line.split(',')}
        if not configured_devices <= devices:
            raise ClusterError('configured host GPU device is unavailable')
    remaining = config['storage']['max_bytes'] - _check_budget(config)
    for key, value in config['storage'].items():
        if key == 'max_bytes':
            continue
        parent = Path(value)
        while not parent.exists():
            parent = parent.parent
        available = shutil.disk_usage(parent).free
        if available < remaining:
            if config['platform']['kind'] != 'minindn':
                raise ClusterError('insufficient free capacity for the declared storage budget')
            print(f'MiniNDN storage warning: {available} bytes free at {parent}, '
                  f'{remaining} bytes remaining in the configured storage budget. '
                  'Consider cleaning idle files if more space is needed.', file=sys.stderr)
            break


def _start_forwarder(config, node, state, root, directory, children, deadline, guard, spawn,
                     disable_cs=False):
    nfd = node['nfd']
    home = root / ('nfd-' + node['id'])
    _private_directory(home)
    env = _environment(home, nfd['socket'], 'nfd.' + node['id'], state)
    nfdc_env = _environment(root / ('nfdc-' + node['id']), nfd['socket'],
                            'nfdc.' + node['id'], state)
    _private_directory(Path(nfdc_env['HOME']))
    row = None
    if nfd['mode'] == 'managed':
        if Path(nfd['socket']).exists():
            raise ClusterError('managed NFD socket already exists; refusing to replace it')
        Path(nfd['socket']).parent.mkdir(parents=True, exist_ok=True)
        path = directory / 'nfd.conf'
        path.write_text(_nfd_config(nfd['socket'], nfd['port'],
                                    performance_only=state.get('performance_only', False),
                                    cs_max_packets=0 if disable_cs else nfd.get('cs_max_packets', 0)))
        child, row = spawn('nfd.' + node['id'], 'nfd',
                           [shutil.which('nfd'), '--config', str(path)], env, node['id'])
        children.append(({'id': row['id'], 'kind': 'nfd'}, child, row))
    nfdc = shutil.which('nfdc')
    while True:
        guard()
        try:
            result = subprocess.run([nfdc, 'status', 'show'], env=nfdc_env,
                                    stdin=subprocess.DEVNULL, capture_output=True,
                                    timeout=min(5, max(0.01, deadline - time.monotonic())))
        except subprocess.TimeoutExpired:
            # A timed-out status query is another failed readiness sample.
            # The next guard checks the child and the overall deadline.
            result = None
        if result is not None and result.returncode == 0:
            (directory / 'nfd-status.txt').write_bytes(result.stdout)
            if row is not None:
                info = Path(nfd['socket']).lstat()
                if not stat.S_ISSOCK(info.st_mode):
                    raise ClusterError('managed NFD did not create its configured socket')
                row['socket'] = {'path': nfd['socket'],
                                 'identity': [info.st_dev, info.st_ino, info.st_mtime_ns]}
                write_json(root / 'state.json', state)
            break
        time.sleep(0.1)
    if disable_cs:
        configured = subprocess.run([nfdc, 'cs', 'config', 'capacity', '0'], env=nfdc_env,
                                    capture_output=True, timeout=5, check=True)
        info = subprocess.run([nfdc, 'cs', 'info'], env=nfdc_env,
                              capture_output=True, timeout=5, check=True)
        if b'capacity=0' not in info.stdout or b'nEntries=0' not in info.stdout:
            raise ClusterError('REPO_BENCHMARK_CS_NOT_ZERO:' + node['id'])
        (directory / 'benchmark-cs-zero.txt').write_bytes(configured.stdout + info.stdout)
    _configure_group_strategy(nfdc, nfdc_env, config, directory, deadline, guard, node=node)


def _sample_repo_benchmark(directory, children, boundary):
    """Observe only this owner's live native actors; counters include protocol traffic."""
    def exited_during_sample(child):
        # Procfs can lose exe and counters before waitpid reports the exit.
        try:
            child.wait(timeout=0.05)
        except subprocess.TimeoutExpired:
            return False
        return True

    sample = dict(monotonicNs=time.monotonic_ns(), boundary=boundary, actors={})
    for actor, child, row in children:
        if actor['kind'] not in ('repo', 'requester') or child.poll() is not None:
            continue
        try:
            proof = row['proof']
            actual = process_identity(proof['pid'])
            if not actual:
                if exited_during_sample(child):
                    continue
                raise ClusterError('benchmark actor identity changed')
            same_process = all(actual[key] == proof[key] for key in ('pid', 'uid', 'start_ticks'))
            if same_process and actual.get('state') == 'Z' and exited_during_sample(child):
                continue
            if not same_process or actual['exe'] != proof['exe']:
                if child.poll() is not None:
                    continue
                raise ClusterError('benchmark actor identity changed')
            process = Path('/proc') / str(proof['pid'])
            fields = (process / 'stat').read_text().rsplit(')', 1)[1].split()
            result = dict(pid=proof['pid'], processCpuNs=(int(fields[11]) + int(fields[12])) *
                          1000000000 // os.sysconf('SC_CLK_TCK'), interfaces={})
            for line in (process / 'status').read_text().splitlines():
                if line.startswith(('VmRSS:', 'VmHWM:')):
                    result[line.split(':')[0] + 'Bytes'] = int(line.split()[1]) * 1024
            result['io'] = {key: int(value) for key, value in
                            (line.split(':', 1) for line in (process / 'io').read_text().splitlines())}
            for line in (process / 'net/dev').read_text().splitlines()[2:]:
                name, values = line.split(':', 1)
                if name.strip() != 'lo':
                    values = values.split()
                    result['interfaces'][name.strip()] = dict(rxBytes=int(values[0]),
                                                              txBytes=int(values[8]))
            sample['actors'][actor['kind']] = result
        except (FileNotFoundError, ProcessLookupError):
            # Exit may race any procfs read, including identity capture. Only
            # the owned child's terminal status makes a missing sample normal.
            if not exited_during_sample(child):
                raise
    with (directory / 'repo-file-process-statistics.jsonl').open('a') as output:
        output.write(json.dumps(sample, sort_keys=True) + '\n')


def _cpu_siblings(cpu):
    path = Path(f'/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list')
    try:
        siblings = set()
        for group in path.read_text().strip().split(','):
            ends = group.split('-')
            first, last = int(ends[0]), int(ends[-1])
            if len(ends) > 2 or first < 0 or last < first:
                raise ValueError(group)
            siblings.update(range(first, last + 1))
        if cpu not in siblings:
            raise ValueError(cpu)
        return siblings
    except (OSError, ValueError) as error:
        raise ClusterError(f'cannot determine SMT siblings of CPU {cpu}') from error


def _benchmark_cpu_placement(config, placement):
    isolated = (isinstance(placement, dict) and set(placement) == {'isolated_provider_cores'}
                and isinstance(placement['isolated_provider_cores'], dict))
    if isolated:
        placement = placement['isolated_provider_cores']
    if not isinstance(placement, dict) or not placement:
        raise ClusterError('benchmark CPU placement requires an actor-to-CPU mapping')
    actors = {a['id']: a for a in config['actors'] if not a['external']}
    if config.get('operation', 'run') == 'run':
        missing = sorted(actor for actor, spec in actors.items()
                         if spec['kind'] == 'provider' and actor not in placement)
        if missing:
            raise ClusterError('CPU placement is missing Providers: ' + ', '.join(missing))
    known = set(actors)
    known.update('nfd.' + n['id'] for n in config['nodes'] if n['nfd']['mode'] == 'managed')
    available = os.sched_getaffinity(0)
    provider_by_cpu = {}
    for actor, cpus in placement.items():
        if (actor not in known or not isinstance(cpus, list) or not cpus or
                any(type(cpu) != int or cpu not in available for cpu in cpus) or
                len(set(cpus)) != len(cpus)):
            raise ClusterError('invalid benchmark CPU placement for ' + str(actor))
        config_actor = actors.get(actor)
        if config_actor is not None and config_actor['kind'] == 'provider':
            budget = config_actor['resources']['cpus']
            if len(cpus) != budget:
                raise ClusterError(f'Provider {actor} declares {budget} CPUs but its CPU list '
                                   f'contains {len(cpus)}')
            for cpu in cpus:
                owner = provider_by_cpu.setdefault(cpu, actor)
                if owner != actor:
                    raise ClusterError(f'Providers {owner} and {actor} share CPU {cpu}')
    if isolated:
        if known - placement.keys():
            raise ClusterError('isolated placement missing actors: ' +
                               ', '.join(sorted(known - placement.keys())))
        for cpu, owner in provider_by_cpu.items():
            if not _cpu_siblings(cpu).issubset(placement[owner]):
                raise ClusterError(f'Provider {owner} lacks the full physical core of CPU {cpu}')
        for actor, cpus in placement.items():
            if actors.get(actor, {}).get('kind') != 'provider' and provider_by_cpu.keys() & set(cpus):
                raise ClusterError(f'{actor} overlaps a Provider CPU')
    return {actor: sorted(cpus) for actor, cpus in placement.items()}


@contextlib.contextmanager
def _support_affinity(config, placement):
    providers = {actor['id'] for actor in config['actors'] if actor['kind'] == 'provider'}
    support = {cpu for name, cpus in placement.items() if name not in providers for cpu in cpus}
    if not support:
        raise ClusterError('isolated placement needs CPUs for orchestration')
    original = os.sched_getaffinity(0)
    try:
        os.sched_setaffinity(0, support)
        if os.sched_getaffinity(0) != support:
            raise ClusterError('orchestrator CPU affinity mismatch')
        yield
    finally:
        os.sched_setaffinity(0, original)


def _up(source, root, timeout, debug=False, timing=False, prepare_only=False, repo_benchmark=None,
        warmup_first_turn=False, cpu_placement=None, performance_only=False):
    # The repo benchmark loads its own frozen operation; the inference prepare
    # projection would rewrite it to operation=prepare and drop its fields.
    config = (load_deployment(source) if repo_benchmark is not None else
              load_deployment(source, prepare_only=True) if prepare_only
              else load_deployment(source))
    if repo_benchmark is not None and repo_benchmark.get('phase') != 'read':
        # The allocation materializes and verifies a frozen source recipe on
        # its own /tmp. The submitting host has a different filesystem.
        generated = (config['platform']['kind'] == 'slurm-apptainer' and
                     config.get('operation') == 'repo-benchmark' and
                     'source_recipe' in config['repo_benchmark'])
        if not generated:
            input_path = Path(repo_benchmark.get('source', ''))
            file_bytes = repo_benchmark.get('file_bytes', 500_000_000)
            if (not input_path.is_absolute() or input_path.is_symlink() or
                    not input_path.is_file() or input_path.stat().st_size != file_bytes):
                raise ClusterError(f'Repo benchmark requires a regular {file_bytes}-byte input')
    if performance_only:
        requester = config.get('requester', {})
        request = requester.get('request', {})
        workload = request.get('workload')
        streaming = (request.get('generation_mode') == 'TOKEN_STREAMING' and not workload and
                     requester.get('fixed_placement') and requester.get('conversation', {}).get('journal'))
        final_only = (request.get('generation_mode') == 'TOKEN_FINAL' and workload and
                      workload['mode'] == 'closed-loop' and workload['concurrency'] == 1 and
                      not workload.get('interval_ms', 0))
        if (config['platform']['kind'] != 'minindn' or not (streaming or final_only) or
                requester.get('kv_handoff') or request.get('independent_requests') or
                requester.get('model_input', {}).get('mode') not in
                (('source', 'source-cache') if final_only else ('source', 'stored')) or
                any('conversation_id' in t for t in requester.get('turns', [])) or
                any(a['external'] or a.get('resources', {}).get('gpu_devices')
                    for a in config['actors'])):
            raise ClusterError('performance-only requires managed MiniNDN CPU conversation or serial TOKEN_FINAL inference')
        captures = ('sample-kv-state-values', 'capture-complete-kv-state',
                    'capture-logits-output', 'capture-ort-profiles')
        if any(a.get('parameters', {}).get(flag) for a in config['actors'] for flag in captures):
            raise ClusterError('performance-only cannot run with KV, logits, or ORT profile capture')
        config['performance_only'] = True
    if warmup_first_turn:
        requester = config['requester']
        request = requester.get('request', {})
        conversation = requester.get('conversation', {})
        initial = conversation.get('turn', {})
        turns = requester.get('turns', [])
        if (config['platform']['kind'] != 'minindn' or 'fixed_placement' not in requester or
                request.get('generation_mode') != 'TOKEN_STREAMING' or
                request.get('independent_requests') or request.get('workload') or
                request.get('application_request_id') or
                requester.get('model_input', {}).get('mode') not in ('source', 'stored') or
                not conversation.get('journal') or initial.get('mode') != 'FULL_CONTEXT' or
                'parent_state_file' in initial or 'parent_checkpoint_digest' in initial or
                'kv_handoff' in requester or not turns or
                any('conversation_id' in turn for turn in turns) or
                any(a['external'] or a['id'] == _WARMUP_REQUESTER_ID for a in config['actors'])):
            raise ClusterError('warmup requires a fresh fixed-placement MiniNDN conversation')
        config['warmup_first_turn'] = True
    if repo_benchmark is not None:
        cpu_placement = repo_benchmark.get('cpu_placement')
    isolate = isinstance(cpu_placement, dict) and isinstance(
        cpu_placement.get('isolated_provider_cores'), dict)
    if cpu_placement is not None or (repo_benchmark is not None and 'cpu_placement' in repo_benchmark):
        if config['platform']['kind'] != 'minindn':
            raise ClusterError('benchmark CPU placement requires local MiniNDN')
        cpu_placement = _benchmark_cpu_placement(config, cpu_placement)
        if warmup_first_turn:
            requester_id = next(a['id'] for a in config['actors'] if a['kind'] == 'requester')
            if requester_id in cpu_placement:
                cpu_placement[_WARMUP_REQUESTER_ID] = cpu_placement[requester_id]
        if repo_benchmark is None:
            config['cpu_placement'] = cpu_placement
    else:
        cpu_placement = {}
    prepare_only = config.get('operation') in ('prepare', 'cache-prepare')
    if timeout > 86400 and (config['platform']['kind'] != 'minindn' or
                            prepare_only or repo_benchmark is not None):
        raise ClusterError('timeout above 86400 seconds requires a MiniNDN inference run')
    if repo_benchmark is not None:
        if config['platform']['kind'] == 'minindn':
            if not prepare_only:
                raise ClusterError('Repo file benchmark requires the local MiniNDN prepare owner')
            # The local MiniNDN path executes the installed binary directly, so
            # its identity must match the release manifest here. The Slurm path
            # runs the binary inside the SIF; its manifest and ELF closure are
            # verified by the container preflight instead.
            binary = Path(config['release']['prefix']) / 'bin/ndnsf-repo-file-benchmark'
            manifest = _read_json(Path(config['release']['manifest']))['files']
            expected = manifest.get(str(binary), {}).get('installed', {})
            if (expected.get('kind') != 'file' or not binary.is_file() or binary.is_symlink() or
                    expected.get('sha256') != hashlib.sha256(binary.read_bytes()).hexdigest() or
                    not os.access(binary, os.X_OK)):
                raise ClusterError('Repo file benchmark must match the installed release manifest')
        elif 'signing_certificate' in repo_benchmark:
            raise ClusterError('explicit Repo benchmark signing certificate requires local MiniNDN')
        elif repo_benchmark.get('phase', 'write-read') != 'write-read':
            raise ClusterError('independent Repo benchmark phases require local MiniNDN')
        elif config['platform']['kind'] != 'slurm-apptainer':
            raise ClusterError('Repo file benchmark requires MiniNDN or Slurm')
    if config['platform']['kind'] == 'slurm-apptainer':
        from .slurm import up
        return up(config, source, root, timeout, debug, timing, repo_benchmark)
    if (timeout > 3600 and config['platform']['kind'] != 'minindn' and
            (prepare_only or not is_split_wan_host(config))):
        raise ClusterError('timeout above 3600 seconds requires MiniNDN or slurm-apptainer '
                           'or a split Wan workstation inference run')
    _private_directory(root)
    with _lock(root), contextlib.ExitStack() as scope:
        old = _read_state(root)
        identity = config if repo_benchmark is None else dict(config, repo_benchmark=repo_benchmark)
        digest = hashlib.sha256(json.dumps(identity, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
        if old and (old['status'] != 'STOPPED' or old.get('needs_closeout')):
            if old['configuration_sha256'] != digest:
                raise ClusterError('active deployment configuration differs; close it before a new up')
            # Acquiring this lock proves no previous up still owns it. A saved
            # nonterminal record is interrupted even when called in the same PID.
            return _snapshot(old)  # never resubmit a finite Requester
        trust_proof = _inspect_trust_resources(config, timeout)
        try:
            _host_preflight(config)
        except (RuntimeError, ValueError, OSError) as error:
            error.trust_resource_proof = trust_proof
            raise
        if isolate:
            scope.enter_context(_support_affinity(config, cpu_placement))
        lease = _acquire_cache_lease(config, root)
        state = {'schema': 'ndnsf-di-host-operation-v1', 'deployment_id': config['deployment_id'],
                 'boot_id': uuid.uuid4().hex, 'configuration_sha256': digest,
                 'manager': process_identity(os.getpid()),
                 'diagnostic_logging': debug,
                 'runtime_timing': timing,
                 'operation': 'prepare' if prepare_only else 'run',
                 'status': 'STARTING', 'launches': [], 'source': str(source),
                 **({'cache_lease': str(lease)} if lease is not None else {})}
        if config.get("requester", {}).get("request", {}).get("placement_advisor") == "online":
            state["advice_executable"] = str(Path(config["release"]["prefix"]) / "bin" /
                                             "DI_NativeRequester")
        if performance_only:
            state['performance_only'] = True
        if repo_benchmark is not None:
            state['operation'] = 'repo-benchmark'
            state['repo_benchmark'] = dict(repo_benchmark)
        state['external_references'] = [dict(id=a['id'], kind=a['kind'], identity=a['identity'],
                                              verification='NOT_PROBED')
                                        for a in config['actors'] if a['external']]
        directory = Path(config['storage']['evidence_root']) / config['deployment_id'] / state['boot_id']
        _private_directory(directory)
        state['evidence_root'] = str(directory)
        write_json(directory / 'trust-resources.json', trust_proof)
        write_json(root / 'state.json', state)
        write_json(directory / 'configuration.json', config)
        children = []
        started = time.monotonic()
        deadline = started + timeout
        last_budget = started
        request_start = None
        request_child = None
        request_actor = None
        facility = None
        edge = None

        def guard():
            nonlocal last_budget
            _cancelled(root, state)
            _consume_provider_stops(root, state, children)
            _check_running(children)
            if time.monotonic() >= deadline:
                raise ClusterError('DEPLOYMENT_TIMEOUT:' + state['status'])
            if time.monotonic() - last_budget >= 1:
                state['storage_bytes'] = _check_budget(config)
                last_budget = time.monotonic()
        try:
            if config['platform']['kind'] == 'minindn':
                from .minindn import MiniNdnFacility
                facility = MiniNdnFacility(config, root, state, deadline)
                facility.start(guard)

            def spawn(actor_id, kind, argv, env, node_id):
                if facility is None:
                    return _spawn(state, root, actor_id, kind, argv, env, guard)
                settings = dict(launcher=facility.launcher(node_id),
                                network_namespace=facility.namespace(node_id))
                placement_id = 'nfd.' + node_id if kind == 'fast-forwarder' else actor_id
                if placement_id in cpu_placement:
                    settings['cpu_affinity'] = cpu_placement[placement_id]
                return _spawn(state, root, actor_id, kind, argv, env, guard, **settings)

            launches = []
            for actor in config['actors']:
                if actor['external']:
                    continue
                guard()
                if repo_benchmark is None:
                    argv, env = _native_launch(config, actor, directory, state)
                else:
                    argv, env = _native_launch(config, actor, directory, state,
                                               repo_benchmark=repo_benchmark)
                checked = subprocess.run([str(Path(config['release']['prefix']) / 'bin/ndnsf-identity-check'),
                                          actor['credential_home'], actor['identity']],
                                         env=env, stdin=subprocess.DEVNULL, capture_output=True,
                                         timeout=min(15, max(0.01, deadline - time.monotonic())))
                (directory / (actor['id'] + '-identity.log')).write_bytes(checked.stdout + checked.stderr)
                if checked.returncode:
                    raise ClusterError('IDENTITY_PREFLIGHT_FAILED:' + actor['id'])
                guard()
                if warmup_first_turn and actor['kind'] == 'requester':
                    launches.append(_warmup_requester_launch(config, actor, directory, state))
                launches.append((actor, argv, env))
            fast_nodes = config['platform'].get('forwarder') == 'fast'
            for node in config['nodes']:
                if fast_nodes:
                    continue
                node_directory = directory if facility is None else directory / ('nfd-' + node['id'])
                node_directory.mkdir(exist_ok=True)
                if repo_benchmark is None:
                    _start_forwarder(config, node, state, root, node_directory, children,
                                     deadline, guard, spawn)
                else:
                    _start_forwarder(config, node, state, root, node_directory, children,
                                     deadline, guard, spawn, disable_cs=True)
            if facility is not None:
                if fast_nodes or any('fast_tensor_port' in node for node in config['nodes']):
                    facility.routes(directory, guard, spawn, children)
                else:
                    facility.routes(directory, guard)
                if config['platform'].get('egress'):
                    facility.shape(directory, guard, 'initial')
                if 'uplink' in config['platform']:
                    facility.connect_uplink(directory, guard, spawn, children)
                elif 'requester_edge' in config:
                    edge = facility.accept_requester(directory, guard, spawn, children)
            # NAC clients need the Controller's PUBPARAMS. Providers also probe the
            # Repo at startup, which can race a large store reopening its index.
            has_repo = any(actor['kind'] == 'repo' for actor, _, _ in launches)
            phases = ((('artifact-authority', 'repo'), ('provider',)) if has_repo
                      else (('artifact-authority', 'provider'),))
            for kinds in (('controller',), *phases):
                pending = []
                for actor, argv, env in launches:
                    if actor['kind'] not in kinds:
                        continue
                    guard()
                    child, row = spawn(actor['id'], actor['kind'], argv, env, actor['node'])
                    children.append((actor, child, row))
                    pending.append((actor, child, row))
                while pending:
                    guard()
                    _check_running(children)
                    pending = [item for item in pending if not _ready(item[2], item[0], state)]
                    if pending and time.monotonic() >= deadline:
                        raise ClusterError('NATIVE_READINESS_TIMEOUT:' + ','.join(a['id'] for a, _, _ in pending))
                    if pending:
                        time.sleep(0.1)
            guard()
            state['status'] = 'SERVICES_READY'
            request = config['requester'].get('request', {})
            # Sampled stateless operations (e.g. Wan) have no token workload loop.
            snapshot = facility is not None and ('workload' in request or 'sampling' in request)
            if snapshot or edge:
                facility.snapshot(directory, guard, 'before')
            if pending == [] and any(a['kind'] in ('provider', 'artifact-authority', 'repo')
                                     for a, _, _ in children):
                for reference in state['external_references']:
                    if reference['kind'] == 'controller':
                        reference['verification'] = 'NATIVE_PERMISSION_BOOTSTRAP'
            write_json(root / 'state.json', state)
            if edge:
                relay = next(row for actor, _, row in children if actor['id'] == 'requester-edge')
                relay['serving'] = True
                facility.serve_requester(directory, guard, edge)
                facility.snapshot(directory, guard, 'after')
                if config['platform'].get('egress'):
                    facility.shape(directory, guard, 'final')
            for actor, argv, env in launches:
                if actor['kind'] != 'requester':
                    continue
                guard()
                if repo_benchmark is not None:
                    _sample_repo_benchmark(directory, children, 'before-requester')
                last_sample = time.monotonic()
                request_start = time.monotonic()
                request_actor = actor['id']
                request_child = None
                warming = warmup_first_turn and request_actor == _WARMUP_REQUESTER_ID
                request_receipt = {'exit_code': None, 'completion': 'RUNNING',
                                   'started_unix_seconds': time.time(), 'oracle': 'NOT_RUN'}
                if warmup_first_turn:
                    request_receipt['started_steady_ns'] = time.monotonic_ns()
                state['warmup' if warming else 'requester'] = request_receipt
                barrier = config['requester'].get('test_network_barrier')
                if barrier and any(os.path.lexists(barrier[key])
                                   for key in ('ready_file', 'release_file')):
                    raise ClusterError('MININDN_STALE_NETWORK_BARRIER')
                child, row = spawn(actor['id'], actor['kind'], argv, env, actor['node'])
                if performance_only:
                    request_receipt['started_steady_ns'] = row['started_steady_ns']
                request_child = child
                request_receipt['pid'] = child.pid
                children.append((actor, child, row))
                state['status'] = 'PREPARING' if prepare_only else 'REQUEST_RUNNING'
                write_json(root / 'state.json', state)
                while child.poll() is None:
                    guard()
                    _check_running(children)
                    if barrier:
                        facility.switch_if_ready(directory, guard, barrier)
                    if repo_benchmark is not None and time.monotonic() - last_sample >= 1:
                        _sample_repo_benchmark(directory, children, 'running')
                        last_sample = time.monotonic()
                    if time.monotonic() >= deadline:
                        raise ClusterError('REQUESTER_TIMEOUT')
                    time.sleep(0.1)
                if facility is not None and config['platform'].get('egress'):
                    facility.shape(directory, guard, 'final')
                    if not child.returncode and barrier and not facility.switched:
                        raise ClusterError('MININDN_NETWORK_SWITCH_MISSING')
                if repo_benchmark is not None:
                    _sample_repo_benchmark(directory, children, 'after-requester')
                elapsed = ((time.monotonic_ns() - row['started_steady_ns']) / 1e9
                           if performance_only else time.monotonic() - request_start)
                request_receipt.update(exit_code=child.returncode, completion='EXITED',
                                       wall_seconds=elapsed)
                if child.returncode:
                    raise ClusterError(('WARMUP_EXIT:' if warming else 'REQUESTER_EXIT:') +
                                       str(child.returncode))
                terminal = request_receipt['cleanup'] = stop_owned(row['proof'])
                if terminal['status'] != 'ZERO' or terminal['forced']:
                    boundary = 'WARMUP_GROUP_CLEANUP:' if warming else 'REQUESTER_GROUP_CLEANUP:'
                    raise ClusterError(boundary + terminal['status'])
                if snapshot:
                    facility.snapshot(directory, guard, 'after')
                if warming:
                    request_start = None
                    if not Path(config['requester']['model_input']['private_handle_file']).is_file():
                        raise ClusterError('WARMUP_MODEL_HANDLE_MISSING')
                    write_json(root / 'state.json', state)
            state['status'] = ('EXTERNAL_UNVERIFIED' if any(
                r['verification'] == 'NOT_PROBED' for r in state['external_references']) else
                'REPO_BENCHMARK_COMPLETE' if repo_benchmark is not None else
                'PREPARED' if prepare_only else 'COMPLETE')
            state['storage_bytes'] = _check_budget(config)
            state['wall_seconds'] = time.monotonic() - started
            if facility is not None or prepare_only:
                state['execution'] = state['status']
                _close(state, root, facility)
                state['needs_closeout'] = state['status'] != 'STOPPED'
            write_json(root / 'state.json', state)
            write_json(directory / 'operation.json', state)
            return _snapshot(state, root)
        except BaseException as error:
            if facility is not None:
                state['execution'] = 'FAILED'
            state['failure'] = str(error)
            frames = deque(maxlen=8)
            trace = error.__traceback__
            while trace is not None:
                frames.append({'file': trace.tb_frame.f_code.co_filename,
                               'function': trace.tb_frame.f_code.co_name,
                               'line': trace.tb_lineno})
                trace = trace.tb_next
            # Record the failure location without locals, payloads or debug logging.
            state['failure_boundary'] = {'type': type(error).__name__, 'frames': list(frames)}
            state['needs_closeout'] = any(row['kind'] == 'requester' and not row.get('spawn_failed')
                                         for row in state['launches'])
            state['wall_seconds'] = time.monotonic() - started
            if request_start is not None:
                request_receipt.update(completion='INTERRUPTED',
                    active_wall_seconds=time.monotonic() - request_start,
                    exit_code=request_child.poll() if request_child else None)
            handler = signal.signal(signal.SIGTERM, signal.SIG_IGN)
            try:
                if facility is not None:
                    facility.capture_failure(directory)
                result = _close(state, root, facility) if facility else _close(state, root)
            finally:
                signal.signal(signal.SIGTERM, handler)
            if request_start is not None:
                terminal = next((r for r in state['cleanup'] if r['id'] == request_actor), {})
                if request_receipt['exit_code'] is None:
                    request_receipt['exit_code'] = terminal.get('exitCode')
                request_receipt['wall_seconds'] = time.monotonic() - request_start
                write_json(root / 'state.json', state)
                result = _snapshot(state, root)
            write_json(directory / 'operation.json', state)
            if isinstance(error, (KeyboardInterrupt, SystemExit)):
                raise
            return result


def _stop_provider(root, state, actor_id, timeout):
    actor_id = _identifier(actor_id, 'actor.id')
    config = _read_json(Path(state['evidence_root']) / 'configuration.json')
    actor = next((row for row in config['actors'] if row['id'] == actor_id), None)
    row = next((row for row in state['launches'] if row['id'] == actor_id), None)
    if (not actor or actor['kind'] != 'provider' or actor.get('external') or
            not row or not _valid_intent(row, state) or not row.get('proof')):
        raise ClusterError('actor stop requires a managed local Provider')
    request = _provider_stop_request(row)
    if _operator_stop_complete(row):
        return {'status': 'ACTOR_STOPPED', 'actor_id': actor_id,
                'boot_id': state['boot_id'], 'stop': row['operator_stop'],
                'kv_safety': 'NOT_EVALUATED'}
    if state['status'] != 'REQUEST_RUNNING' or not _operation_active(root, state):
        raise ClusterError('actor stop requires an active local request operation')
    if owned_state(row['proof']) != 'RUNNING':
        raise ClusterError('Provider exited before operator stop:' + actor_id)
    if len(json.dumps(request).encode()) > 4096:
        raise ClusterError('Provider stop request exceeds byte limit')
    grace = _provider_stop_grace(row)
    acknowledgement_budget = max(60, grace + 15) if grace is not None else 60
    write_json(_provider_stop_path(root, state, actor_id), request)
    deadline = time.monotonic() + min(timeout, acknowledgement_budget)
    while True:
        if _operator_stop_complete(row):
            return {'status': 'ACTOR_STOPPED', 'actor_id': actor_id,
                    'boot_id': state['boot_id'], 'stop': row['operator_stop'],
                    'kv_safety': 'NOT_EVALUATED'}
        if state['status'] != 'REQUEST_RUNNING' or not _operation_active(root, state):
            raise ClusterError('actor stop requires an active local request operation')
        if time.monotonic() >= deadline:
            raise ClusterError('Provider operator stop acknowledgement timed out')
        time.sleep(0.1)
        current = _read_state(root)
        if (not current or current['boot_id'] != state['boot_id'] or
                current['configuration_sha256'] != state['configuration_sha256']):
            raise ClusterError('operation changed during Provider stop')
        state = current
        row = next((item for item in state['launches'] if item['id'] == actor_id), None)
        if not row or _provider_stop_request(row) != request:
            raise ClusterError('Provider process changed during stop')


def run_cluster(action, path, timeout=1800, *, debug=False, timing=False, actor_id=None,
                repo_benchmark=None, warmup_first_turn=False, cpu_placement=None,
                performance_only=False):
    """Run the host operation or inspect/close its persisted owned processes."""
    maximum = (259200 if action == 'up' else
               86400 if action in ('prepare', 'benchmark-repo') else 3600)
    if type(timeout) not in (int, float) or not 0 < timeout <= maximum:
        raise ClusterError('timeout must be in (0,%d] seconds' % maximum)
    if type(debug) is not bool or (debug and action not in ('up', 'prepare', 'benchmark-repo')):
        raise ClusterError('debug must be a boolean and only applies to up')
    if type(timing) is not bool or (timing and action not in ('up', 'prepare', 'benchmark-repo')):
        raise ClusterError('timing must be a boolean and only applies to up')
    if type(performance_only) is not bool or (performance_only and (action != 'up' or debug or timing)):
        raise ClusterError('performance-only requires up without debug or timing')
    if actor_id is not None and action != 'down':
        raise ClusterError('actor selection only applies to down')
    if action == 'benchmark-repo':
        options = {'sha256', 'source', 'authentication', 'signing_certificate', 'phase', 'reference',
                   'file_bytes',
                   'cpu_placement',
                   *REPO_MANIFEST_BENCHMARK_OPTIONS}
        if (not isinstance(repo_benchmark, dict) or 'sha256' not in repo_benchmark or
                repo_benchmark.keys() - options):
            raise ClusterError('Repo benchmark needs SHA-256 and supported options')
        if repo_benchmark.get('authentication', REPO_BENCHMARK_AUTHENTICATION) != (
                REPO_BENCHMARK_AUTHENTICATION):
            raise ClusterError('Repo file benchmark requires signed manifest authentication')
        digest = repo_benchmark['sha256']
        if (not isinstance(digest, str) or len(digest) != 64 or
                any(c not in '0123456789abcdef' for c in digest)):
            raise ClusterError('Repo benchmark requires a lowercase SHA-256')
        phase = repo_benchmark.get('phase', 'write-read')
        if phase not in ('write-read', 'write', 'read'):
            raise ClusterError('unsupported Repo benchmark phase')
        file_bytes = repo_benchmark.get('file_bytes', 500_000_000)
        if type(file_bytes) is not int or file_bytes not in REPO_BENCHMARK_FILE_SIZES:
            raise ClusterError('Repo benchmark file bytes must be 500000000 or 20000000000')
        invalid = invalid_repo_manifest_benchmark_option(repo_benchmark, phase)
        if invalid is not None:
            raise ClusterError('invalid manifest benchmark option for this phase: ' + invalid)
        if ('manifest-read-total-window' in repo_benchmark and
                'manifest-read-pipeline' not in repo_benchmark):
            raise ClusterError('manifest-read-total-window requires manifest-read-pipeline')
        if phase == 'read' and 'source' in repo_benchmark:
            raise ClusterError('independent Repo benchmark read uses a reference file')
        if phase == 'write-read':
            if 'reference' in repo_benchmark:
                raise ClusterError('combined Repo benchmark does not use a reference file')
        else:
            reference = Path(repo_benchmark.get('reference', ''))
            if not reference.is_absolute() or reference.is_symlink():
                raise ClusterError('Repo benchmark needs an absolute reference file path')
            if phase == 'read' and not reference.is_file():
                raise ClusterError('Repo benchmark read needs an existing reference file')
            if phase == 'write' and (reference.exists() or not reference.parent.is_dir()):
                raise ClusterError('Repo benchmark write needs a new reference file')
    elif repo_benchmark is not None:
        raise ClusterError('Repo benchmark inputs apply only to benchmark-repo')
    if warmup_first_turn and action != 'up':
        raise ClusterError('requester warmup applies only to cluster up')
    if cpu_placement is not None and action != 'up':
        raise ClusterError('CPU placement applies only to cluster up or a MiniNDN Repo benchmark')
    source, root = _locator(path)
    if action in ('up', 'prepare', 'benchmark-repo'):
        def terminate(signum, frame):
            raise KeyboardInterrupt('SIGTERM')
        handler = signal.signal(signal.SIGTERM, terminate)
        try:
            if action == 'benchmark-repo':
                return _up(source, root, timeout, debug, timing, prepare_only=True,
                           repo_benchmark=repo_benchmark)
            if action == 'prepare':
                return _up(source, root, timeout, debug, timing, prepare_only=True)
            if warmup_first_turn or cpu_placement is not None or performance_only:
                return _up(source, root, timeout, debug, timing,
                           warmup_first_turn=warmup_first_turn, cpu_placement=cpu_placement,
                           performance_only=performance_only)
            return _up(source, root, timeout, debug, timing)
        finally:
            signal.signal(signal.SIGTERM, handler)
    if root.exists():
        _private_directory(root)
    state = _read_state(root)
    if state and state['schema'] == 'ndnsf-di-slurm-operation-v1':
        if actor_id is not None:
            raise ClusterError('actor stop is only supported by the local deployment owner')
        from .slurm import run_slurm
        return run_slurm(action, source, root, timeout, debug)
    if action == 'status' or state is None:
        if actor_id is not None:
            raise ClusterError('actor stop requires an existing local deployment')
        return _snapshot(state, root)
    if action != 'down':
        raise ClusterError('unsupported cluster action')
    if actor_id is not None:
        return _stop_provider(root, state, actor_id, timeout)
    write_json(root / 'cancel.json', {'boot_id': state['boot_id']})
    deadline = time.monotonic() + min(timeout, 60)
    while True:
        try:
            with _lock(root):
                state = _read_state(root)
                state['needs_closeout'] = False
                result = _close(state, root)
                write_json(Path(state['evidence_root']) / 'operation.json', state)
                return result
        except ClusterError as error:
            if not str(error).startswith('DEPLOYMENT_BUSY') or time.monotonic() >= deadline:
                raise
            time.sleep(0.1)
