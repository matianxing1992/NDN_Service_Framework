"""Node-side exact-image execution; application behavior stays in native roles."""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import runpy
import signal
import socket
import stat
import subprocess
import tempfile
import time
from types import SimpleNamespace

from . import cluster
from .deployment_config import (GGUF_REQUESTER_INDEX_PATHS, GGUF_REQUESTER_METADATA_DIRECTORY,
                                _digest_file, _name, _read_json, actor_file_keyring,
                                provider_cache_path, provider_recipient_map, track_wan_component_paths,
                                uses_gguf_folder, uses_local_gguf)
from .trust_resources import TrustResourceError, describe_failure


SCRIPTS = Path(__file__).parent / '_container/adapters/slurm-apptainer/scripts'


def load_frozen(path, digest, boot_id, release_digest, *, private_parent=True):
    """Check the frozen control input without probing every remote role's files."""
    source = Path(path)
    if (not source.is_absolute() or source.resolve() != source or
            not re.fullmatch('[0-9a-f]{64}', digest) or
            not re.fullmatch('[0-9a-f]{32}', boot_id) or
            not re.fullmatch('[0-9a-f]{64}', release_digest)):
        raise cluster.ClusterError('CONTAINER_FROZEN_BINDING_INVALID')
    info = source.lstat()
    if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or
            stat.S_IMODE(info.st_mode) != 0o600):
        raise cluster.ClusterError('CONTAINER_FROZEN_FILE_NOT_PRIVATE')
    if private_parent:
        cluster._private_directory(source.parent)
    config = _read_json(source)
    actual = hashlib.sha256(json.dumps(config, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
    if (actual != digest or config.get('schema') != 'ndnsf-di-deployment-v1' or
            config.get('platform', {}).get('kind') != 'slurm-apptainer'):
        raise cluster.ClusterError('CONTAINER_FROZEN_CONFIGURATION_MISMATCH')
    if _digest_file(Path(config['release']['manifest'])) != release_digest:
        raise cluster.ClusterError('CONTAINER_RELEASE_MANIFEST_MISMATCH')
    return config


def _canonical(path):
    value = Path(path)
    if (not value.is_absolute() or str(value).startswith('//') or
            value.resolve() != value or '..' in value.parts or
            any(character in str(value) for character in (':', ',', '\n', '\r'))):
        raise cluster.ClusterError('CONTAINER_BIND_PATH_INVALID:' + str(value))
    return value


def _contains(parent, child):
    return parent == child or parent in child.parents


def _gguf_provider_roles(config, actor):
    """Select only this actor's GGUF artifacts from the native service manifest."""
    manifest = _read_json(_canonical(config['model']['manifest']))
    service = next((row for row in manifest.get('services', [])
                    if row.get('name') == config['network']['service']), {})
    role_option = actor['parameters'].get('roles', 'all')
    roles = {name.strip() for name in role_option.split(',') if name.strip()}
    selected = {}
    for artifact in service.get('artifacts', []):
        role = artifact.get('role')
        if role_option != 'all' and role not in roles:
            continue
        if artifact.get('kind') != 'gguf' or not isinstance(role, str) or not role or (
                role in selected):
            raise cluster.ClusterError('CONTAINER_GGUF_ROLE_INVALID:' + actor['id'])
        metadata = artifact.get('metadata', {})
        for key in ('ggufMaterialIndex', 'ggufRoleIndex', 'ggufShardDirectory'):
            path = metadata.get(key)
            if not isinstance(path, str) or not path:
                raise cluster.ClusterError('CONTAINER_GGUF_ROLE_PATH_MISSING:' + role + ':' + key)
        selected[role] = metadata
    if not selected or (role_option != 'all' and selected.keys() != roles):
        raise cluster.ClusterError('CONTAINER_GGUF_ROLE_MISSING:' + actor['id'])
    return selected


def _mount_gguf_provider_material(config, actor, add):
    for metadata in _gguf_provider_roles(config, actor).values():
        add(metadata['ggufMaterialIndex'])
        add(metadata['ggufRoleIndex'])
        add(metadata['ggufShardDirectory'], directory=True)


def gguf_staging_inputs(config, actor):
    source = _canonical(config['platform']['gguf_shard_source'])
    scratch = _canonical(config['storage']['scratch_root'])
    if Path('/tmp') not in scratch.parents:
        raise cluster.ClusterError('CONTAINER_GGUF_SCRATCH_OUTSIDE_JOB_TMP')
    owner = _canonical(scratch / config['deployment_id'] / 'gguf-material' / actor['id'])
    catalog = config['requester']['catalog']['source']
    indexes = tuple(_canonical(catalog[key]) for key in GGUF_REQUESTER_INDEX_PATHS)
    metadata = _canonical(catalog[GGUF_REQUESTER_METADATA_DIRECTORY])
    for path in (source, metadata, *indexes, owner):
        _admit_runtime_mount(path, config)
        if any(_contains(path, Path(item['credential_home'])) or
               _contains(Path(item['credential_home']), path)
               for item in config['actors'] if not item['external']):
            raise cluster.ClusterError('CONTAINER_GGUF_CREDENTIAL_OVERLAP:' + str(path))
    if (not source.is_dir() or not metadata.is_dir() or
            not all(path.is_file() for path in indexes) or
            any(_contains(owner, path) or _contains(path, owner)
                for path in (source, metadata, *indexes))):
        raise cluster.ClusterError('CONTAINER_GGUF_STAGING_INPUT_INVALID')
    roles = _gguf_provider_roles(config, actor)
    for role, fields in roles.items():
        if (Path(role).name != role or role in ('.', '..') or
                _canonical(fields['ggufShardDirectory']) != owner / role):
            raise cluster.ClusterError('CONTAINER_GGUF_STAGING_DESTINATION:' + role)
        if tuple(_canonical(fields[key]) for key in ('ggufMaterialIndex', 'ggufRoleIndex')) != indexes:
            raise cluster.ClusterError('CONTAINER_GGUF_STAGING_INDEX_MISMATCH:' + role)
    return owner, source, indexes, metadata, roles


def check_nfd_listeners(nfd):
    """Check the actual step namespace. NFD must still bind both ports itself."""
    if len(os.fsencode(nfd.get('socket', ''))) >= 108:
        raise cluster.ClusterError('NATIVE_NFD_SOCKET_PATH_TOO_LONG')
    for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
        with socket.socket(socket.AF_INET, kind) as listener:
            listener.bind(('', nfd['port']))


def job_tmp():
    """Record the allocation's separate physical /tmp mount before large writes."""
    try:
        mounts = json.loads(subprocess.check_output(
            ['findmnt', '--json', '--mountpoint', '/tmp', '--output', 'SOURCE,FSTYPE,FSROOT'],
            timeout=5))['filesystems']
        mount, = mounts
        source = mount['source'].split('[', 1)[0]
        job = os.environ['SLURM_JOB_ID']
        if (not re.fullmatch(r'[0-9]+', job) or not source.startswith('/dev/') or
                job not in Path(mount['fsroot']).parts):
            raise ValueError('mount is not backed by this job disk')
        return mount
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as error:
        raise cluster.ClusterError('CONTAINER_JOB_TMP_REQUIRED') from error


def stage_gguf_material(config, args, actor, evidence, home, endpoint, staging, run, require_active):
    owner, source, indexes, metadata, roles = staging
    platform = config['platform']
    image = stage_image(config, args, evidence, home, actor['id'], endpoint,
                        require_active=require_active)
    host_env, workdir = _apptainer_host_environment(evidence)
    # The native indexer uses only the Requester catalog and its existing source limit.
    # Keep all other Requester configuration, inputs and credentials out of this image.
    spec = evidence / 'gguf-staging-requester.json'
    requester = config['requester']
    cluster.write_json(spec, dict(schema='ndnsf-di-native-requester-v1',
                                 catalog=requester['catalog'], limits=requester['limits']))
    isolated_home = owner / '.home'
    cluster._private_directory(isolated_home)
    command = [platform['apptainer'], 'exec', '--cleanenv', '--containall', '--no-eval',
               '--no-mount', 'cwd,hostfs,bind-paths', '--pwd', '/tmp', *workdir,
               '--home', f'{isolated_home}:/home/ndnsf-smoke']
    for path in (spec, *indexes, metadata):
        command += ['--bind', f'{path}:{path}:ro']
    tool = str(Path(config['release']['prefix']) / 'bin/ndnsf-di-gguf-index')
    receipts = []
    for role, fields in roles.items():
        destination = str(owner / role)
        copied = run([*command, '--bind', f'{source}:{source}:ro', '--bind', f'{owner}:{owner}:rw',
                      image, tool, '--stage-pipeline-material', str(spec), role, str(source),
                      destination], host_env)
        reopened = run([*command, '--bind', f'{owner}:{owner}:ro', image, tool,
                        '--pipeline-material', str(spec), role, destination], host_env)
        receipt = json.loads(reopened)
        if (receipt != json.loads(copied) or
                receipt['schema'] != 'ndnsf-di-gguf-pipeline-staging-v1' or
                receipt['materialIndexDigest'] != fields['ggufMaterialIndexDigest'] or
                receipt['modelManifestDigest'] != fields['ggufModelManifestDigest'] or
                receipt['stagedMaterialVerified'] is not True or
                [row['role'] for row in receipt['roles']] != [role]):
            raise cluster.ClusterError('CONTAINER_GGUF_STAGING_RECEIPT_MISMATCH:' + role)
        receipts.append(receipt)
    return receipts


def _apptainer_host_environment(evidence):
    """Give Apptainer and contained temporary directories job-local disk."""
    host_env = {key: value for key, value in os.environ.items()
                if key in ('PATH', 'LANG', 'LC_ALL', 'TZ', 'CUDA_VISIBLE_DEVICES') or
                key.startswith('SLURM_')}
    job = host_env.get('SLURM_JOB_ID')
    if not job:
        return host_env, []
    if not re.fullmatch(r'[0-9]+', job):
        raise cluster.ClusterError('APPTAINER_SLURM_JOB_ID_INVALID')
    root = Path('/tmp') / f'ndnsf-di-apptainer-{os.getuid()}-{job}'
    cluster._private_directory(root)
    temporary = root / 'tmp'
    session = root / 'sessions' / hashlib.sha256(str(evidence).encode()).hexdigest()
    for path in (temporary, session):
        cluster._private_directory(path)
    host_env.update(TMPDIR=str(temporary), APPTAINER_TMPDIR=str(temporary),
                    APPTAINER_DISABLE_CACHE='true')
    return host_env, ['--workdir', str(session)]


def _source_cache_overlays(config, kind, actor=None):
    if kind not in ('requester', 'provider'):
        return {}
    platform = config['platform']
    sources = {part: platform['source_cache_' + part] for part in ('payloads', 'objects')
               if 'source_cache_' + part in platform}
    if not sources:
        return {}
    if kind == 'provider':
        cache = _canonical(actor['parameters']['cache-compatibility-source-dir'])
    else:
        cache = _canonical(config['requester']['model_input']['source_directory'])
    return {_canonical(cache / part): _canonical(source) for part, source in sources.items()}


def _admit_runtime_mount(value, config):
    forbidden = [Path(item) for item in ('/usr', '/lib', '/lib64', '/bin', '/sbin',
                                         '/proc', '/sys', '/dev')]
    forbidden.append(Path(config['release']['prefix']))
    if value == Path('/') or any(_contains(root, value) or _contains(value, root)
                                 for root in forbidden):
        raise cluster.ClusterError('CONTAINER_RUNTIME_OVERLAY_FORBIDDEN:' + str(value))


def _large_data_mount(config, actor, evidence, mounts):
    """Put Core's default file-publication directory on owned, budgeted disk."""
    if actor is None:
        return None
    target = Path('/tmp/ndnsf-large-data')
    _admit_runtime_mount(target, config)
    if mounts.get(evidence) != 'rw' or any(
            _contains(target, path) or _contains(path, target) for path in mounts):
        raise cluster.ClusterError('CONTAINER_LARGE_DATA_TARGET_CONFLICT')
    # Publications are disposable bulk data, not durable measurement evidence.
    # Bind the spool to this exact actor/boot through its unique evidence path.
    source = _canonical(Path(config['storage']['scratch_root']) / 'large-data' /
                        hashlib.sha256(str(evidence).encode()).hexdigest())
    if _contains(Path('/var/tmp'), source):
        raise cluster.ClusterError('CONTAINER_SYSTEM_TMP_FORBIDDEN:' + str(source))
    cluster._private_directory(source)
    return source, target


def _journal_root_mount(config, actor, evidence, mounts):
    """Expose a private parent without binding other identities' journal data."""
    if actor is None or actor['kind'] != 'requester':
        return None
    journal = config['requester'].get('conversation', {}).get('journal')
    if not journal:
        return None
    target = _canonical(journal['state_root'])
    _admit_runtime_mount(target, config)
    identity = journal['identity']
    if not isinstance(identity, str) or not identity or identity in ('.', '..') or any(
            character in identity for character in '/\\'):
        raise cluster.ClusterError('CONTAINER_JOURNAL_IDENTITY_INVALID')
    child = _canonical(target / identity)
    if mounts.get(child) != 'rw' or any(
            path != child and (_contains(target, path) or _contains(path, target))
            for path in mounts):
        raise cluster.ClusterError('CONTAINER_JOURNAL_PARENT_CONFLICT:' + str(target))
    source = _canonical(evidence / 'journal-parent')
    cluster._private_directory(source)
    if any(path.name != identity for path in source.iterdir()):
        raise cluster.ClusterError('CONTAINER_JOURNAL_PARENT_NOT_EMPTY')
    placeholder = _canonical(source / identity)
    cluster._private_directory(placeholder)
    if any(placeholder.iterdir()):
        raise cluster.ClusterError('CONTAINER_JOURNAL_PLACEHOLDER_NOT_EMPTY')
    return source, target


def step_visibility(actor):
    """Validate the current process visibility without translating device numbers."""
    if actor is None or not actor['resources']['gpu_devices']:
        return ''
    visibility = os.environ.get('CUDA_VISIBLE_DEVICES', '')
    devices = visibility.split(',')
    if (not os.environ.get('SLURM_STEP_GPUS') or not os.environ.get('SLURM_STEP_ID') or
            not visibility or any(not re.fullmatch(
                '(?:[0-9]+|GPU-[0-9a-fA-F-]+|MIG-[A-Za-z0-9_./-]+)', token) for token in devices) or
            len(devices) != len(actor['resources']['gpu_devices']) or len(set(devices)) != len(devices)):
        raise cluster.ClusterError('CONTAINER_STEP_GPU_VISIBILITY_INVALID')
    return visibility


def management_role_id(kind, node_id):
    value = kind + '.' + node_id
    return value if len(value) <= 128 else kind + '.' + hashlib.sha256(node_id.encode()).hexdigest()


def gpu_selectors(role):
    values = role.get('resources', {}).get('gpu_devices', [])
    if any(not re.fullmatch(
            r'(?:0|[1-9][0-9]*|GPU-[0-9a-fA-F-]+|allocated:(?:[0-9]|[1-5][0-9]|6[0-3]))',
            value) for value in values):
        raise cluster.ClusterError('ALLOCATION_GPU_SELECTOR_INVALID:' + role['id'])
    return values


def gpu_slots(role, allocation):
    """Resolve physical identity or allocation-relative index through native UUID order."""
    devices = gpu_selectors(role)
    if not devices:
        return []
    if allocation is None:
        raise cluster.ClusterError('ALLOCATION_GPU_OBSERVATION_REQUIRED:' + role['id'])
    allocated = allocation['devices']
    if not 0 < len(allocated) <= 64:
        raise cluster.ClusterError('ALLOCATION_GPU_CAPACITY_INVALID')
    slots = []
    for device in devices:
        if device.startswith('allocated:'):
            slot = int(device[len('allocated:'):])
            matches = [slot] if slot < len(allocated) else []
        else:
            matches = [index for index, item in enumerate(allocated)
                       if device in (item['physical_id'], item['uuid'])]
        if len(matches) != 1 or matches[0] in slots:
            raise cluster.ClusterError('ALLOCATION_GPU_NOT_UNIQUELY_ALLOCATED:' + role['id'])
        slots.append(matches[0])
    return slots


def read_gpu_probe(output, args, node, role_id, count, *, visibility=None, step_id=None):
    """Validate a native SIF platform observation, without inferring inference success."""
    records = []
    for line in output.splitlines():
        try:
            item = json.loads(line)
        except (ValueError, UnicodeError):
            continue
        if isinstance(item, dict) and item.get('event') == 'NDNSF_DI_GPU_PROBE':
            records.append(item)
    if len(records) != 1:
        raise cluster.ClusterError('ALLOCATION_GPU_NATIVE_PROBE_MISSING_OR_DUPLICATE')
    value = records[0]
    expected = dict(schema='ndnsf-di-gpu-probe-v1', boot_id=args.boot_id,
                    configuration_sha256=args.configuration_sha256, release_sha256=args.release_sha256,
                    role_id=role_id, job_id=os.environ['SLURM_JOB_ID'], device_order='PCI_BUS_ID',
                    visibility=visibility if visibility is not None else ','.join(map(str, range(count))))
    if (any(value.get(key) != item for key, item in expected.items()) or
            not isinstance(value.get('step_id'), str) or not re.fullmatch(r'[0-9]+', value['step_id']) or
            (step_id is not None and value['step_id'] != step_id) or
            not isinstance(value.get('host'), str) or node['host'] not in (
                value['host'], value['host'].split('.')[0]) or not value.get('step_gpus')):
        raise cluster.ClusterError('ALLOCATION_GPU_OBSERVATION_MISMATCH:' + node['id'])
    visible, inventory = value.get('visible_uuids'), value.get('inventory')
    if (not isinstance(visible, list) or not 0 < count <= 64 or len(visible) != count or
            any(not isinstance(uuid, str) or not re.fullmatch(r'GPU-[0-9a-fA-F-]+', uuid) for uuid in visible) or
            len(set(visible)) != count or not isinstance(inventory, list) or not 0 < len(inventory) <= 256):
        raise cluster.ClusterError('ALLOCATION_GPU_NATIVE_INVENTORY_INVALID')
    if any(not isinstance(item, dict) or not isinstance(item.get('physical_id'), str) or
           not re.fullmatch(r'0|[1-9][0-9]*', item['physical_id']) or
           not isinstance(item.get('uuid'), str) for item in inventory):
        raise cluster.ClusterError('ALLOCATION_GPU_NATIVE_INVENTORY_INVALID')
    if (len({item['physical_id'] for item in inventory}) != len(inventory) or
            len({item['uuid'] for item in inventory}) != len(inventory)):
        raise cluster.ClusterError('ALLOCATION_GPU_NATIVE_INVENTORY_NOT_UNIQUE')
    devices = []
    for uuid in visible:
        matches = [item for item in inventory if item['uuid'] == uuid]
        if len(matches) != 1:
            raise cluster.ClusterError('ALLOCATION_GPU_UUID_NOT_IN_NATIVE_INVENTORY')
        devices.append(dict(matches[0]))
    return dict(schema='ndnsf-di-gpu-allocation-v1', node_id=node['id'], status='OBSERVED',
                boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
                release_sha256=args.release_sha256, job_id=value['job_id'], step_id=value['step_id'],
                host=value['host'], visibility=value['visibility'], devices=devices, native_probe=value)


def load_gpu_allocation(path, args, config, node):
    info = path.lstat()
    if (path.resolve() != path or not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or
            stat.S_IMODE(info.st_mode) != 0o600):
        raise cluster.ClusterError('CONTAINER_GPU_ALLOCATION_NOT_PRIVATE')
    value = _read_json(path)
    if not isinstance(value, dict) or 'native_probe' not in value:
        raise cluster.ClusterError('CONTAINER_GPU_ALLOCATION_INVALID')
    admitted = read_gpu_probe(json.dumps(value['native_probe']), args, node,
        management_role_id('gpu-probe', node['id']), config['platform']['slurm']['gpu']['count'])
    if admitted != value:
        raise cluster.ClusterError('CONTAINER_GPU_ALLOCATION_MISMATCH')
    return admitted


def _prepare_repository_locks(paths):
    """Prepare exact native sidecars without acquiring or replacing their leases."""
    def validate(path, info):
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid() or
                stat.S_IMODE(info.st_mode) != 0o600 or info.st_nlink != 1):
            raise cluster.ClusterError('CONTAINER_REPO_LOCK_INVALID:' + str(path))

    # Validate every existing sidecar before creating any absent one.
    existing = {}
    for path in sorted(paths):
        _canonical(path)
        try:
            info = path.lstat()
        except FileNotFoundError:
            existing[path] = None
        else:
            validate(path, info)
            existing[path] = (info.st_dev, info.st_ino)
    for path, previous in existing.items():
        _canonical(path)
        flags = os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC
        if previous is None:
            flags |= os.O_CREAT | os.O_EXCL
        try:
            descriptor = os.open(path, flags, 0o600)
        except OSError as error:
            raise cluster.ClusterError('CONTAINER_REPO_LOCK_OPEN:' + str(path) + ':' + str(error)) from error
        try:
            info = os.fstat(descriptor)
            validate(path, info)
            _canonical(path)
            current = path.lstat()
            validate(path, current)
            identity = (info.st_dev, info.st_ino)
            if identity != (current.st_dev, current.st_ino) or (
                    previous is not None and identity != previous):
                raise cluster.ClusterError('CONTAINER_REPO_LOCK_CHANGED:' + str(path))
        finally:
            os.close(descriptor)


def _oracle_reference_inputs(config, args):
    """Resolve verifier-only inputs; C++ retains model/checkpoint admission."""
    descriptor = getattr(args, 'model_reference_source', None)
    enabled = bool(getattr(args, 'model_reference', False) or descriptor)
    if not enabled:
        return [], [], set()
    if args.management != 'oracle':
        raise cluster.ClusterError('CONTAINER_MODEL_REFERENCE_ORACLE_ONLY')
    if not os.environ.get('SLURM_JOB_ID'):
        raise cluster.ClusterError('CONTAINER_MODEL_REFERENCE_REQUIRES_SLURM')
    expected = config['requester'].get('catalog', {}).get('source', {})
    if not isinstance(expected, dict):
        raise cluster.ClusterError('CONTAINER_REFERENCE_SOURCE_REQUIRED:catalog')
    supplied = expected
    command, inputs = ['--model-reference'], []
    if descriptor:
        descriptor = _canonical(descriptor)
        info = descriptor.lstat()
        if not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= 16384:
            raise cluster.ClusterError('CONTAINER_REFERENCE_DESCRIPTOR_INVALID')
        document = _read_json(descriptor)
        if (not isinstance(document, dict) or set(document) != {'schema', 'source'} or
                document['schema'] != 'ndnsf-di-model-reference-source-v1' or
                not isinstance(document['source'], dict)):
            raise cluster.ClusterError('CONTAINER_REFERENCE_DESCRIPTOR_INVALID')
        supplied = document['source']
        identity = lambda value: {k: v for k, v in value.items()
                                  if k not in ('file', 'initializer_file')}
        if identity(supplied) != identity(expected):
            raise cluster.ClusterError('CONTAINER_REFERENCE_SOURCE_IDENTITY')
        command += ['--model-reference-source', str(descriptor)]
        inputs.append(descriptor)
    fields = ['file']
    if expected.get('initializer_bytes', 0):
        fields.append('initializer_file')
    elif 'initializer_file' in supplied:
        raise cluster.ClusterError('CONTAINER_REFERENCE_EXTRA_INITIALIZER')
    for field in fields:
        if not isinstance(supplied.get(field), str) or not supplied[field]:
            raise cluster.ClusterError('CONTAINER_REFERENCE_SOURCE_REQUIRED:' + field)
        inputs.append(_canonical(supplied[field]))
    keys = config['requester'].get('conversation', {}).get('journal', {}).get('keys', [])
    if (not isinstance(keys, list) or not 0 < len(keys) <= 16 or
            any(not isinstance(item, dict) or not isinstance(item.get('file'), str)
                for item in keys)):
        raise cluster.ClusterError('CONTAINER_REFERENCE_CHECKPOINT_KEYS_REQUIRED')
    return command, inputs, {_canonical(item['file']) for item in keys}


def _deepseek_oracle_inputs(config, args):
    """Resolve the Spec272 DeepSeek tensor reference and captured evidence.

    The independent-request oracle compares every captured tensor against a
    frozen reference index plus the providers' ``.kv-complete`` capture files.
    All of these inputs are read-only: the reference directory and the requester
    inputs are bound at their exact absolute paths, and the capture logs are
    bound file-by-file. No checkout directory is ever mounted.
    """
    index = getattr(args, 'deepseek_reference_index', None)
    diagnostic = bool(getattr(args, 'deepseek_diagnostic', False))
    if not index:
        if diagnostic:
            raise cluster.ClusterError('CONTAINER_DEEPSEEK_REFERENCE_REQUIRED')
        return [], []
    if args.management != 'oracle' or not os.environ.get('SLURM_JOB_ID'):
        raise cluster.ClusterError('CONTAINER_DEEPSEEK_REFERENCE_ORACLE_ONLY')
    index = _canonical(Path(index))
    info = index.lstat()
    if (not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= (1 << 20)
            or index.name != 'index.json'):
        raise cluster.ClusterError('CONTAINER_DEEPSEEK_REFERENCE_INVALID')
    reference = index.parent
    inputs = [reference]
    command = ['--deepseek-reference-index', str(index)]
    if diagnostic:
        command.append('--deepseek-diagnostic')
    requester = next((actor for actor in config['actors']
                      if actor['kind'] == 'requester' and not actor['external']), None)
    if requester is None:
        raise cluster.ClusterError('CONTAINER_DEEPSEEK_REQUESTER_REQUIRED')
    runtime = (args.deployment.parent / 'actors' / requester['id'] / 'runtime'
               / config['deployment_id'])
    requester_config = runtime / (requester['id'] + '.json')
    if not requester_config.is_file():
        raise cluster.ClusterError('CONTAINER_DEEPSEEK_REQUESTER_CONFIG_MISSING')
    inputs.append(requester_config)
    requested = config['requester']
    statistics = requested.get('statistics_file')
    if not isinstance(statistics, str) or not Path(statistics).is_file():
        raise cluster.ClusterError('CONTAINER_DEEPSEEK_REQUESTER_STATISTICS_MISSING')
    inputs.append(Path(statistics))
    for turn in requested.get('turns', []):
        for field in ('input_file', 'options_file', 'output_file'):
            path = turn.get(field)
            if not isinstance(path, str) or not Path(path).is_file():
                raise cluster.ClusterError('CONTAINER_DEEPSEEK_TURN_INPUT_MISSING:' + field)
            inputs.append(Path(path))
    for actor in config['actors']:
        if actor['kind'] != 'provider':
            continue
        declared = actor.get('parameters', {}).get('statistics-file')
        if not isinstance(declared, str) or not declared:
            raise cluster.ClusterError('CONTAINER_DEEPSEEK_PROVIDER_STATISTICS_MISSING')
        for path in (Path(declared), Path(declared + '.kv-complete')):
            if not path.is_file():
                raise cluster.ClusterError('CONTAINER_DEEPSEEK_CAPTURE_MISSING:' + str(path))
            inputs.append(path)
    return command, inputs


def _wan_oracle_inputs(config, args):
    fixture = getattr(args, 'wan_fixture', None)
    reference = getattr(args, 'wan_reference', None)
    conditioned = getattr(args, 'wan_conditioned_reference', None)
    if not (fixture or reference or conditioned):
        return [], []
    if (args.management != 'oracle' or not os.environ.get('SLURM_JOB_ID') or
            'wan_generation' not in config['requester'] or
            getattr(args, 'model_reference', False) or getattr(args, 'model_reference_source', None) or
            getattr(args, 'require_fixed_role_conversation', None)):
        raise cluster.ClusterError('CONTAINER_WAN_ORACLE_REQUIRES_SLURM_WAN_DEPLOYMENT')
    if fixture:
        path = _canonical(fixture)
        return ['--fixture', str(path)], [path]
    descriptor, workload, initial = map(_canonical, conditioned or reference)
    command = ['--conditioned-reference' if conditioned else '--reference', str(descriptor),
               '--workload', str(workload), '--initial-latent', str(initial)]
    return command, [descriptor.parent, workload, initial]


def role_mounts(config, source, actor=None, *, node=None, management=None,
                trust_resources=(), oracle_inputs=(), verification_keys=(),
                phase_id=None):
    """Preserve absolute runtime paths while exposing only one role's inputs."""
    source = _canonical(source)
    node = node or next(item for item in config['nodes'] if item['id'] == actor['node'])
    if management:
        role_id = management_role_id(management, node['id'])
        evidence = source.parent / 'nodes' / node['id'] / management
        home = Path(config['storage']['state_root']) / config['deployment_id'] / (role_id + '-home')
        kind = management
        if kind == 'nfd' and node['nfd']['mode'] != 'managed':
            raise cluster.ClusterError('CONTAINER_EXTERNAL_NFD_NOT_OWNED')
    else:
        role_id, kind = actor['id'], actor['kind']
        evidence = source.parent / 'actors' / role_id
        base_evidence = evidence
        if phase_id:
            # A bounded phase owns an independent runtime root and receipt.
            evidence = evidence / 'phases' / phase_id
        home = Path(actor['credential_home'])
    # Only private output directories may be created. Credentials are never copied
    # or synthesized; native identity admission checks the provisioned HOME.
    if not management and not home.is_dir():
        raise cluster.ClusterError('CONTAINER_CREDENTIAL_HOME_MISSING')
    cluster._private_directory(home)
    cluster._private_directory(evidence)
    protected = [Path(item['credential_home']) for item in config['actors']
                 if not item['external'] and (kind == 'oracle' or item['node'] == node['id']) and
                 (management or item['id'] != role_id)]
    checkpoint = config['security'].get('controller_recovery_checkpoint')
    if checkpoint and kind != 'controller':
        protected.append(Path(checkpoint).parent)
    credential_homes = {_canonical(path) for path in protected}
    verification_keys = {_canonical(path) for path in verification_keys}
    if (oracle_inputs or verification_keys) and kind != 'oracle':
        raise cluster.ClusterError('CONTAINER_REFERENCE_INPUTS_ORACLE_ONLY')
    requester = config['requester']
    authority = config['artifact_authority'].get('authority', {})
    if kind != 'requester':
        if 'requester_private_key_file' in requester.get('grant', {}):
            protected.append(Path(requester['grant']['requester_private_key_file']))
        model_input = requester.get('model_input', {})
        protected.extend(Path(value) for key, value in model_input.items()
                         if key in ('private_handle_file', 'preparation_state_file'))
        if (model_input.get('mode') == 'publish-stored' and
                'stored_part_material_bytes' in requester['catalog'].get('publication', {})):
            protected.append(Path(model_input['preparation_state_file']).parent)
        journal = requester.get('conversation', {}).get('journal', {})
        if kind != 'oracle' or not verification_keys:
            protected.extend(Path(item['file']) for item in journal.get('keys', []))
    if kind != 'artifact-authority':
        protected.extend(Path(authority[key]) for key in ('authority_private_key_file', 'content_key_file')
                         if key in authority)
    # Mapping values are path references; inspect no foreign private-key bytes.
    for provider in config['actors']:
        if (provider['external'] or provider['kind'] != 'provider' or
                (kind != 'oracle' and provider['node'] != node['id'])):
            continue
        mapping = provider['parameters'].get('recipient-key-map')
        if provider['id'] != role_id and 'selection-offer-key-file' in provider['parameters']:
            protected.append(Path(provider['parameters']['selection-offer-key-file']))
        if mapping:
            mapping_path = _canonical(mapping)
            for identity, key_path in _read_json(mapping_path).items():
                selected = _canonical(mapping_path.parent / key_path)
                if (management or provider['id'] != role_id or
                        _name(identity, 'recipient.identity') != _name(actor['identity'], 'actor.identity')):
                    protected.append(selected)
    protected = [_canonical(path) for path in protected]
    mounts = {}
    repository_locks = set()
    def add(path, *, writable=False, directory=False, credential=False, create_file=False,
            verification_key=False):
        value = _canonical(path)
        if (writable or create_file) and _contains(Path('/var/tmp'), value):
            raise cluster.ClusterError('CONTAINER_SYSTEM_TMP_FORBIDDEN:' + str(value))
        _admit_runtime_mount(value, config)
        excluded = set()
        if verification_key:
            if (kind != 'oracle' or value not in verification_keys or writable or directory or
                    credential or create_file):
                raise cluster.ClusterError('CONTAINER_REFERENCE_KEY_INVALID')
            info = value.lstat()
            if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.geteuid() or
                    info.st_nlink != 1 or info.st_mode & 0o77 or info.st_size != 32):
                raise cluster.ClusterError('CONTAINER_REFERENCE_KEY_NOT_PRIVATE')
            # Expose one declared verification key, never its credential directory.
            excluded = credential_homes
        if any((_contains(value, secret) or _contains(secret, value)) and secret not in excluded
               for secret in protected):
            raise cluster.ClusterError('CONTAINER_FOREIGN_CREDENTIAL_EXPOSURE:' + str(value))
        if directory:
            if writable:
                cluster._private_directory(value)
            elif not value.is_dir():
                raise cluster.ClusterError('CONTAINER_INPUT_DIRECTORY_MISSING:' + str(value))
        elif create_file:
            repository_locks.add(value)
        elif not value.is_file() or not os.access(value, os.R_OK):
            # Unix sockets are admitted separately below, never as model files.
            raise cluster.ClusterError('CONTAINER_INPUT_FILE_MISSING:' + str(value))
        if writable and not credential and any(_contains(value, path) for path in (home, source)):
            raise cluster.ClusterError('CONTAINER_WRITABLE_INPUT_OVERLAP:' + str(value))
        mode = 'rw' if writable else 'ro'
        if value in mounts and mounts[value] != mode:
            raise cluster.ClusterError('CONTAINER_BIND_MODE_CONFLICT:' + str(value))
        mounts[value] = mode

    def output(path):
        add(Path(path).parent, writable=True, directory=True)

    add(home, writable=True, directory=True, credential=True)
    add(evidence, writable=True, directory=True)
    add(source)
    add(config['release']['manifest'])
    if kind == 'oracle':
        wan = requester.get('wan_generation')
        from .allocation import _receipt_path, _roles
        add(config['platform']['build_record'])
        for filename in ('allocation.json', 'operation.json'):
            add(source.parent / filename)
        for current in config['nodes']:
            add(source.parent / 'nodes' / current['id'] / 'host-audit-final.json')
        for role in _roles(config):
            add(_receipt_path(SimpleNamespace(deployment=source), role))
            if role['kind'] != 'nfdc':
                add(source.parent / 'nodes' / role['node'] / ('host-audit-' + role['id'] + '.json'))
        gpu_nodes = {item['node'] for item in config['actors'] if not item['external'] and
                     item.get('resources', {}).get('gpu_devices')}
        for current in gpu_nodes:
            add(source.parent / 'nodes' / current / 'gpu-allocation.json')
        for current in config['actors']:
            if current['external'] or current['kind'] not in ('requester', 'provider'):
                continue
            runtime = source.parent / 'actors' / current['id'] / 'runtime' / config['deployment_id']
            if current['kind'] == 'requester':
                add(runtime / (current['id'] + '.json'))
                if wan is None:
                    add(requester.get('statistics_file',
                                      str(runtime / (current['id'] + '-statistics.jsonl'))))
            else:
                add(current['parameters'].get('statistics-file', str(runtime / (current['id'] + '-statistics.jsonl'))))
                if wan is not None and (runtime / (current['id'] + '.log')).is_file():
                    add(runtime / (current['id'] + '.log'))
        if wan is not None and 'actor_log_root' in config['storage']:
            # Host-side actor logging keeps Provider logs outside the evidence tree.
            # Mount the configured root so the oracle resolves the same files.
            add(Path(config['storage']['actor_log_root']), directory=True)
        if wan is not None:
            add(wan['output_directory'], directory=True)
        for turn in requester.get('turns', []):
            for key in ('input_file', 'options_file', 'output_file', 'checkpoint_output_file'):
                if key in turn:
                    add(turn[key])
        for path in oracle_inputs:
            # The Spec272 DeepSeek reference is a directory; every other oracle
            # input is an exact read-only file.
            add(path, directory=Path(path).is_dir())
        for path in sorted(verification_keys):
            add(path, verification_key=True)
        return role_id, home, evidence, mounts, repository_locks
    if kind == 'nfd':
        add(Path(node['nfd']['socket']).parent, writable=True, directory=True)
    elif kind != 'gpu-probe':
        endpoint = _canonical(node['nfd']['socket'])
        if not stat.S_ISSOCK(endpoint.lstat().st_mode):
            raise cluster.ClusterError('CONTAINER_NFD_SOCKET_MISSING')
        mounts[endpoint] = 'ro'
    if management:
        return role_id, home, evidence, mounts, repository_locks
    if actor['resources']['gpu_devices']:
        add(source.parent / 'nodes' / node['id'] / 'gpu-allocation.json')
    for key in ('trust_schema', 'controller_certificate'):
        add(config['security'][key])
    keyring = actor_file_keyring(config, actor)
    if keyring:
        add(keyring)
    for path in trust_resources:
        add(path)
    if kind == 'controller':
        add(config['security']['controller_policy'])
        if checkpoint:
            if not Path(checkpoint).parent.is_dir():
                raise cluster.ClusterError('CONTROLLER_RECOVERY_DIRECTORY_MISSING')
            output(checkpoint)
        handoff = actor.get('parameters', {}).get('signer-handoff-file')
        if handoff:
            add(handoff)
    elif kind == 'provider':
        params = actor['parameters']
        if not params.get('selection-provisioned'):
            for path in config['model'].values():
                add(path)
        if uses_local_gguf(requester):
            _mount_gguf_provider_material(config, actor, add)
        if 'gguf-strata-cache-root' in params:
            add(params['gguf-strata-cache-root'], directory=True)
        if 'gguf-chat-runtime-config' in params:
            runtime = _canonical(params['gguf-chat-runtime-config'])
            if runtime.stat().st_size > 4096:
                raise cluster.ClusterError('CONTAINER_GGUF_CHAT_RUNTIME_CONFIG_INVALID')
            spec = _read_json(runtime)
            if not isinstance(spec, dict) or spec.get('schema') != 'ndnsf-di-gguf-chat-runtime-v1':
                raise cluster.ClusterError('CONTAINER_GGUF_CHAT_RUNTIME_CONFIG_INVALID')
            add(runtime)
            for key in ('executable', 'cache_root'):
                if not isinstance(spec.get(key), str) or not Path(spec[key]).is_absolute():
                    raise cluster.ClusterError('CONTAINER_GGUF_CHAT_RUNTIME_CONFIG_INVALID:' + key)
                add(spec[key], directory=key == 'cache_root')
        add(params['grant-authority-public-key'])
        # NativeProtectedGrantCredentials reads the registry beside this hint,
        # then the declared public key relative to the registry's parent root.
        registry = _canonical(Path(params['grant-authority-public-key']).parent / 'trust-root-registry-v1.json')
        add(registry)
        relative = Path(_read_json(registry)['artifactPolicyAuthority']['publicKeyPath'])
        if relative.is_absolute() or '..' in relative.parts or not relative.parts:
            raise cluster.ClusterError('CONTAINER_REGISTRY_KEY_PATH_INVALID')
        add(registry.parent.parent / relative)
        add(params['recipient-key-map'])
        for path in provider_recipient_map(params['recipient-key-map'], actor['identity']).values():
            add(path)
        add(params.get('artifact-cache-dir', provider_cache_path(
                config['storage']['cache_root'], actor['identity'])),
            writable=True, directory=True)
        if 'cache-compatibility-source-dir' in params:
            add(params['cache-compatibility-source-dir'], directory=True)
        if 'compute-benchmark' in params:
            # Key the local measurement to the compute host, not the SIF builder.
            add('/etc/machine-id')
            add(params['compute-benchmark'], directory=True)
            add(params['compute-benchmark-store'], writable=True, directory=True)
        if 'statistics-file' in params:
            output(params['statistics-file'])
        if 'selection-offer-key-file' in params:
            add(params['selection-offer-key-file'])
    elif kind == 'repo':
        add(config['storage']['repo_root'], writable=True, directory=True)
    elif kind == 'artifact-authority':
        for key in ('trust_schema_file', 'authority_private_key_file', 'requester_public_key_file',
                    'content_key_file'):
            if key in authority:
                add(authority[key])
        for path in authority.get('recipient_public_key_files', {}).values():
            add(path)
        for path in authority.get('requester_public_key_files', {}).values():
            add(path)
    elif kind == 'requester':
        wan = requester.get('wan_generation')
        if wan is not None:
            for field in ('denoiser_config_file', 'decoder_config_file'):
                add(wan[field])
            if 'tokenizer' in wan:
                add(wan['tokenizer']['file'])

            def add_component_inputs(values, fields, location, *, exists=True):
                if not exists:
                    raise cluster.ClusterError('CONTAINER_WAN_COMPONENT_OUTPUT:' + location)
                for field in fields:
                    if field in values:
                        add(values[field])

            track_wan_component_paths(requester, add_component_inputs, shared_source_cache=True)
            # Only the job-local native commit is writable inside the image.
            output(cluster._wan_clip_path(config, evidence / 'runtime' / config['deployment_id']))
        for key, path in requester.get('grant', {}).items():
            if key.endswith('_file'):
                add(path)
        for path in requester.get('offer_admission', {}).get('public_key_files', {}).values():
            add(path)
        model_input = requester.get('model_input', {})
        if model_input.get('mode') == 'source-cache':
            # Keep source payloads immutable. Only the small native object
            # store needs writes; Providers receive the whole cache read-only.
            cache = Path(model_input['source_directory'])
            add(cache, directory=True)
            add(cache / 'objects', writable=True, directory=True)
        if model_input.get('mode') == 'stored':
            add(model_input['private_handle_file'])
        elif model_input.get('mode') in ('source', 'publish-stored'):
            for key in ('preparation_state_file', 'private_handle_file'):
                output(model_input[key])
        if (model_input.get('mode') in ('source', 'publish-stored', 'source-cache') and
                'tokenizer_digest' in requester.get('catalog', {}).get('publication', {})):
            add(requester['request']['tokenizer_file'])
        if 'options_file' in requester.get('request', {}):
            add(requester['request']['options_file'])
        if config.get('operation') == 'repo-benchmark':
            phase = os.environ.get('NDNSF_BENCHMARK_PHASE', 'write')
            if phase_id:
                from .allocation import benchmark_reference_path
                round_index = os.environ.get('NDNSF_BENCHMARK_ROUND', '')
                if (not round_index.isdecimal() or
                        phase not in ('write', 'read-first', 'read-repeat') or
                        phase_id != f'round-{round_index}.{phase}'):
                    raise cluster.ClusterError('CONTAINER_BENCHMARK_PHASE_INVALID')
                reference = benchmark_reference_path(
                    config, {'round': int(round_index)}, base_evidence)
                if os.environ.get('NDNSF_BENCHMARK_REFERENCE') != str(reference):
                    raise cluster.ClusterError('CONTAINER_BENCHMARK_REFERENCE_MISMATCH')
                if phase == 'write':
                    add(reference.parent, writable=True, directory=True)
                else:
                    add(reference)
            if phase in ('write', 'write-read'):
                add(config['repo_benchmark']['source'])
            return role_id, home, evidence, mounts, repository_locks
        catalog = requester['catalog']
        if uses_local_gguf(requester):
            for key in GGUF_REQUESTER_INDEX_PATHS:
                add(catalog['source'][key])
            add(catalog['source'][GGUF_REQUESTER_METADATA_DIRECTORY], directory=True)
        if uses_gguf_folder(requester):
            add(catalog['source']['gguf_folder'], directory=True)
        for obj in (catalog, catalog.get('source', {})):
            for key in ('file', 'initializer_file'):
                if key in obj:
                    if (obj is catalog.get('source') and
                            model_input.get('mode') in ('source', 'publish-stored') and
                            not Path(obj[key]).exists()):
                        # Native journal recovery decides whether the source is needed.
                        continue
                    add(obj[key])
        for key in ('repository', 'encrypted_repository'):
            if key in requester:
                add(requester[key]['path'], writable=True, directory=True)
                # BackendOwnershipLease uses the canonical backend path plus this suffix.
                lock = Path(str(_canonical(requester[key]['path'])) + '.authority.lock')
                add(lock, writable=True, create_file=True)
        if 'source_cache_path' in requester.get('repository', {}):
            add(requester['repository']['source_cache_path'], writable=True, directory=True)
        for turn in requester.get('turns', []):
            for key in ('input_file', 'options_file'):
                add(turn[key])
            for key in ('output_file', 'checkpoint_output_file'):
                if key in turn:
                    output(turn[key])
        if 'statistics_file' in requester:
            output(requester['statistics_file'])
        conversation = requester.get('conversation', {})
        if 'checkpoint_output_file' in conversation:
            output(conversation['checkpoint_output_file'])
        if 'parent_state_file' in conversation.get('turn', {}):
            add(conversation['turn']['parent_state_file'])
        journal = conversation.get('journal')
        if journal:
            add(Path(journal['state_root']) / journal['identity'], writable=True, directory=True)
            for key in journal['keys']:
                add(key['file'])
    overlays = _source_cache_overlays(config, kind, actor)
    protected_roots = [*mounts, *(Path(item['credential_home']) for item in config['actors']
                                  if not item['external'])]
    for target, local_source in overlays.items():
        label = 'CONTAINER_SOURCE_' + target.name.upper()
        writable = target.name == 'objects' and kind == 'requester'
        if mounts.get(target.parent) != 'ro' or any(
                _contains(local_source, path) or _contains(path, local_source)
                for path in protected_roots):
            raise cluster.ClusterError(label + '_OVERLAP')
        if not target.is_dir() or any(target.iterdir()) or any(
                _contains(target, path) for path in mounts
                if not (writable and path == target and mounts[path] == 'rw')):
            raise cluster.ClusterError(label + '_TARGET_INVALID')
        if not local_source.is_dir():
            raise cluster.ClusterError('CONTAINER_INPUT_DIRECTORY_MISSING:' + str(local_source))
        add(local_source, writable=writable, directory=True)
        del mounts[local_source]
        add(target, writable=writable, directory=True)
        protected_roots.append(local_source)
    # An output parent must not turn an individual read-only mount into writable
    # host access. The provisioned credential HOME is intentionally mutable.
    for target, mode in mounts.items():
        if mode == 'rw' and target != home and any(
                other_mode == 'ro' and _contains(target, other) for other, other_mode in mounts.items()):
            raise cluster.ClusterError('CONTAINER_WRITABLE_INPUT_OVERLAP:' + str(target))
    for target in repository_locks:
        if any(mode == 'ro' and (_contains(target, path) or _contains(path, target))
               for path, mode in mounts.items()):
            raise cluster.ClusterError('CONTAINER_WRITABLE_INPUT_OVERLAP:' + str(target))
    return role_id, home, evidence, mounts, repository_locks


def stage_image(config, args, evidence, home, role_id, endpoint, *, require_active=None):
    """Own the complete staging process group, including timeout/cancel cleanup."""
    platform = config['platform']
    validator = runpy.run_path(str(SCRIPTS / 'validate-local-sif-build-record.py'))
    try:
        validator['validate'](platform['build_record'], platform['sif'], platform['sif_sha256'],
                              verify_sif_hash=False, purpose='deployment')
    except validator['BuildRecordError'] as error:
        raise cluster.ClusterError(str(error)) from error
    root = evidence / 'staging' / config['deployment_id']
    cluster._private_directory(root)
    with cluster._lock(root):
        old = cluster._read_state(root)
        if old:
            if (old['boot_id'] != args.boot_id or
                    old['configuration_sha256'] != args.configuration_sha256):
                raise cluster.ClusterError('SIF_STAGE_OPERATION_MISMATCH')
            if old['status'] != 'STOPPED' or old.get('needs_closeout'):
                raise cluster.ClusterError('SIF_STAGE_PREVIOUS_UNCLOSED:' + str(root))
        return _stage_owned(config, args, root, home, role_id, endpoint, require_active)


def _stage_owned(config, args, root, home, role_id, endpoint, require_active=None):
    state = {'schema': 'ndnsf-di-host-operation-v1', 'deployment_id': config['deployment_id'],
             'boot_id': args.boot_id, 'configuration_sha256': args.configuration_sha256,
             'evidence_root': str(root), 'status': 'STARTING', 'launches': []}
    stage_id = 'stage-' + hashlib.sha256(role_id.encode()).hexdigest()[:24]
    env = cluster._environment(home, endpoint, stage_id, state)
    if 'SLURM_JOB_ID' in os.environ:
        env['SLURM_JOB_ID'] = os.environ['SLURM_JOB_ID']
    if 'NDNSF_SIF_CACHE_DIR' in os.environ:
        env['NDNSF_SIF_CACHE_DIR'] = os.environ['NDNSF_SIF_CACHE_DIR']
    record = _read_json(Path(config['platform']['build_record']))
    deadline = time.monotonic() + args.timeout

    def guard():
        if require_active:
            require_active()
        if time.monotonic() >= deadline:
            raise cluster.ClusterError('SIF_STAGE_TIMEOUT')

    platform = config['platform']
    started = time.monotonic()
    try:
        if platform.get('sif_source') == 'job-tmp':
            if not env.get('SLURM_JOB_ID'):
                raise cluster.ClusterError('SIF_JOB_TMP_REQUIRES_ALLOCATION')
            source = Path(platform['sif'])
            while not source.exists() and not source.is_symlink():
                guard()
                time.sleep(0.2)
            guard()
            info = source.lstat()
            if (Path('/tmp') not in source.parents or source.resolve() != source or
                    not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid()):
                raise cluster.ClusterError('SIF_JOB_TMP_SOURCE_INVALID')
            if info.st_size != record['sif']['bytes']:
                raise cluster.ClusterError('SIF_JOB_TMP_SOURCE_SIZE_MISMATCH')
            cluster._private_directory(source.parent)
        child, row = cluster._spawn(state, root, stage_id, 'staging',
            ['/bin/sh', str(SCRIPTS / 'stage-sif.sh'), platform['sif'],
             platform['sif_sha256'], str(record['sif']['bytes'])], env, guard)
        guard()
        if require_active is None:
            code = child.wait(timeout=max(0.001, deadline - time.monotonic()))
        else:
            while child.poll() is None:
                guard()
                time.sleep(0.05)
            code = child.returncode
        state['exit_code'] = code
    except BaseException as error:
        state['failure'] = str(error) or type(error).__name__
        raise
    finally:
        state['wall_seconds'] = time.monotonic() - started
        # Repeated scheduler TERM must not interrupt the bounded owned closeout.
        handler = signal.signal(signal.SIGTERM, signal.SIG_IGN)
        try:
            result = cluster._close(state, root)
        finally:
            signal.signal(signal.SIGTERM, handler)
    if result['status'] != 'STOPPED':
        raise cluster.ClusterError('SIF_STAGE_CLEANUP_UNKNOWN:' + str(root))
    with Path(row['log']).open('rb') as stream:
        raw = stream.read(1024 * 1024 + 1)
    if len(raw) > 1024 * 1024:
        raise cluster.ClusterError('SIF_STAGE_LOG_TOO_LARGE')
    lines = raw.decode('utf-8').splitlines()
    if code != 0:
        state['failure'] = 'SIF_STAGE_FAILED:' + str(code)
        cluster.write_json(root / 'state.json', state)
        raise cluster.ClusterError('SIF_STAGE_FAILED:' + str(code) + ':' + '\n'.join(lines[-8:]))
    image = lines[-1] if lines else ''
    if not image or not Path(image).is_absolute():
        raise cluster.ClusterError('CONTAINER_STAGED_IMAGE_INVALID')
    return image


def role_cpu_affinity(config, node, actor, management, available):
    """Partition observed Linux CPUs; GPU overlap must not imply CPU overlap."""
    if actor is None and management not in ('nfd', 'nfdc'):
        return None
    pool = sorted(available)
    if len(pool) < node['cpus']:
        raise cluster.ClusterError('CONTAINER_ALLOCATED_CPU_POOL_TOO_SMALL')
    pool = pool[:node['cpus']]
    residents = [item for item in config['actors']
                 if not item['external'] and item['node'] == node['id']]
    managed_nfd = node['nfd']['mode'] == 'managed'
    total = int(managed_nfd) + sum(item['resources']['cpus'] for item in residents)
    if total > len(pool) and not all(item['resources']['allow_sharing'] for item in residents):
        raise cluster.ClusterError('CONTAINER_CPU_SHARING_NOT_AUTHORIZED')
    if actor is None:
        return {pool[0]}  # Finite nfdc shares its managed forwarder's reservation.
    offset = int(managed_nfd)
    for item in residents:
        count = item['resources']['cpus']
        if item['id'] == actor['id']:
            return {pool[(offset + index) % len(pool)] for index in range(min(count, len(pool)))}
        offset += count
    raise cluster.ClusterError('CONTAINER_CPU_ROLE_NOT_FOUND')


def execute(args):
    config = load_frozen(args.deployment, args.configuration_sha256, args.boot_id, args.release_sha256)
    reference_command, reference_inputs, verification_keys = _oracle_reference_inputs(config, args)
    wan_command, wan_inputs = _wan_oracle_inputs(config, args)
    deepseek_command, deepseek_inputs = _deepseek_oracle_inputs(config, args)
    if getattr(args, 'command', None) in ([], ['--']) and args.management not in (
            'oracle', 'gpu-probe'):
        # Keep process orchestration on the host; each child enters the image
        # through this module's explicit native-command route.
        from . import node as node_owner
        args.host_container = True
        result = node_owner.run_role(args)
        print(json.dumps(result, sort_keys=True))
        if result['status'] != 'STOPPED' or result['execution'] not in (
                'COMPLETE', 'SERVICE_STOPPED'):
            raise cluster.ClusterError(result.get('failure') or 'NATIVE_ROLE_FAILED')
        return
    oracle = args.management == 'oracle'
    if not oracle and not os.environ.get('SLURM_JOB_ID'):
        raise cluster.ClusterError('APPTAINER_RUN_REQUIRES_SLURM')
    actor = next((item for item in config['actors'] if item['id'] == args.actor), None)
    if args.actor and (actor is None or actor['external']):
        raise cluster.ClusterError('CONTAINER_OWNED_ACTOR_REQUIRED')
    node_id = actor['node'] if actor else args.node
    node = next((item for item in config['nodes'] if item['id'] == node_id), None)
    if node is None or ((not oracle or reference_command) and node['host'] not in (
            socket.gethostname(), socket.gethostname().split('.')[0])):
        raise cluster.ClusterError('CONTAINER_ALLOCATION_NODE_MISMATCH')
    role_id, home, evidence, mounts, repository_locks = role_mounts(
        config, args.deployment, actor, node=node, management=args.management,
        oracle_inputs=reference_inputs + wan_inputs + deepseek_inputs,
        verification_keys=verification_keys,
        phase_id=getattr(args, 'phase_id', None))
    large_data_mount = _large_data_mount(config, actor, evidence, mounts)
    target_plan = dict(mounts)
    if large_data_mount:
        target_plan[large_data_mount[1]] = 'rw'
    journal_mount = _journal_root_mount(config, actor, evidence, target_plan)
    host_env, job_workdir = _apptainer_host_environment(evidence)
    platform = config['platform']
    probe = args.management == 'gpu-probe'
    if probe and not 0 < platform['slurm']['gpu']['count'] <= 64:
        raise cluster.ClusterError('CONTAINER_GPU_PROBE_COUNT_INVALID')
    gpu = probe or actor is not None and bool(actor['resources']['gpu_devices'])
    visibility = step_visibility({'resources': {'gpu_devices': [None] *
        platform['slurm']['gpu']['count']}} if gpu else actor)
    if gpu and actor is not None:
        allocation = load_gpu_allocation(args.deployment.parent / 'nodes' / node_id /
                                         'gpu-allocation.json', args, config, node)
        slots = gpu_slots(actor, allocation)
        visibility = ','.join(allocation['devices'][slot]['uuid'] for slot in slots)
    image = None
    trust_proof = None
    if actor is not None:
        from .trust_resources import admit_resources, inspect_resources

        image = stage_image(config, args, evidence, home, role_id, node['nfd']['socket'])
        schema = _canonical(config['security']['trust_schema'])
        command = [platform['apptainer'], 'exec', '--cleanenv', '--containall', '--no-eval',
                   '--no-mount', 'hostfs,bind-paths', '--no-home', '--pwd', '/tmp',
                   *job_workdir,
                   '--bind', str(schema) + ':' + str(schema) + ':ro', image,
                   str(Path(config['release']['prefix']) / 'bin/ndnsf-identity-check'),
                   '--trust-resources', str(schema)]
        probe_env = {key: value for key, value in host_env.items() if key != 'CUDA_VISIBLE_DEVICES'}
        resources, trust_proof = inspect_resources(command, schema, probe_env, args.timeout)
        try:
            present = admit_resources(config, resources)
            role_id, home, evidence, mounts, repository_locks = role_mounts(
                config, args.deployment, actor, node=node, trust_resources=present)
        except (RuntimeError, ValueError, OSError) as error:
            error.trust_resource_proof = trust_proof
            raise
        cluster.write_json(evidence / 'trust-resources.json', trust_proof)
        large_data_mount = _large_data_mount(config, actor, evidence, mounts)
        target_plan = dict(mounts)
        if large_data_mount:
            target_plan[large_data_mount[1]] = 'rw'
        journal_mount = _journal_root_mount(config, actor, evidence, target_plan)
    workload = args.command
    if workload[:1] == ['--']:
        workload = workload[1:]
    if oracle:
        if args.command not in ([], ['--']):
            raise cluster.ClusterError('CONTAINER_ORACLE_WORKLOAD_FIXED')
        binary_root = Path(config['release']['prefix']) / 'bin'
        allocation_state = ['--deployment-state', str(args.deployment.parent / 'allocation.json')]
        if wan_command:
            workload = [str(binary_root / 'di-wan-video-oracle'), *allocation_state, *wan_command]
        else:
            if 'wan_generation' in config['requester']:
                raise cluster.ClusterError('CONTAINER_WAN_ORACLE_INPUTS_REQUIRED')
            workload = [str(binary_root / 'multiturn-oracle'), *allocation_state,
                        '--require-multi-token', *reference_command,
                        *deepseek_command]
            fixed_tokens = getattr(args, 'require_fixed_role_conversation', None)
            if fixed_tokens:
                workload += ['--require-fixed-role-conversation', *map(str, fixed_tokens)]
            gpu_nodes = {item['node'] for item in config['actors'] if not item['external'] and
                         item['kind'] == 'provider' and item['resources']['gpu_devices']}
            if len(gpu_nodes) >= 2:
                workload.append('--require-distributed-gpu')
    elif probe:
        workload = [str(Path(config['release']['prefix']) / 'libexec/ndnsf-di/ndnsf-di-device-query'),
                    '--count', str(config['platform']['slurm']['gpu']['count'])]
        if args.command not in ([], ['--']):
            raise cluster.ClusterError('CONTAINER_GPU_PROBE_WORKLOAD_FIXED')
    elif not workload:
        raise cluster.ClusterError('CONTAINER_NATIVE_COMMAND_REQUIRED')
    if image is None:
        image = stage_image(config, args, evidence, home, role_id, node['nfd']['socket'])
    _prepare_repository_locks(repository_locks)
    env = cluster._environment(home, node['nfd']['socket'], role_id,
                              {'boot_id': args.boot_id, 'configuration_sha256': args.configuration_sha256,
                               'release_sha256': args.release_sha256,
                                'diagnostic_logging': args.debug,
                                'runtime_timing': getattr(args, 'timing', False)})
    # cleanenv retains the exact image's declared dependency PATH. Passing the
    # host-side generic PATH here would hide image-specific SDK/venv prefixes.
    env.pop('PATH')
    if actor is not None:
        runtime = evidence / 'runtime' / config['deployment_id']
        cluster._private_directory(runtime)
        _, native_env = cluster._native_launch(config, actor, runtime,
            {'boot_id': args.boot_id, 'configuration_sha256': args.configuration_sha256,
             'release_sha256': args.release_sha256,
             'diagnostic_logging': args.debug, 'runtime_timing': getattr(args, 'timing', False)},
            visible_devices=visibility)
        # Preserve the native command's credentials and backend/thread settings.
        # Loader search paths remain the image's own declared environment.
        env.update({key: value for key, value in native_env.items()
                    if key not in ('PATH', 'LD_LIBRARY_PATH', 'PYTHONPATH')})
    env.update(PYTHONNOUSERSITE='1', PYTHONDONTWRITEBYTECODE='1', TMPDIR='/tmp')

    if large_data_mount and actor['kind'] == 'provider':
        # The contained /tmp is backed by the actor's disk workdir below.
        env['NDNSF_DI_MATERIAL_SCRATCH_DIR'] = '/tmp'
    if os.environ.get('SLURM_JOB_ID'):
        env['SLURM_JOB_ID'] = os.environ['SLURM_JOB_ID']
    if 'SLURM_STEP_ID' in os.environ:
        env['SLURM_STEP_ID'] = os.environ['SLURM_STEP_ID']
    if gpu and 'SLURM_STEP_GPUS' in os.environ:
        env['SLURM_STEP_GPUS'] = os.environ['SLURM_STEP_GPUS']
    env['CUDA_VISIBLE_DEVICES'] = visibility
    env['CUDA_DEVICE_ORDER'] = 'PCI_BUS_ID'
    if actor and 'mps_active_thread_percentage' in actor['resources']:
        raw_pipe = os.environ.get('CUDA_MPS_PIPE_DIRECTORY')
        job = os.environ['SLURM_JOB_ID']
        if (not raw_pipe or not re.fullmatch(r'GPU-[a-fA-F0-9-]{36}', visibility) or
                visibility != os.environ.get('NDNSF_MPS_GPU_UUID')):
            raise cluster.ClusterError('CONTAINER_MPS_DEVICE_BINDING_REQUIRED')
        pipe = _canonical(raw_pipe)
        if pipe.parent != Path('/tmp') or not pipe.name.startswith(f'ndnsf-mps-{job}-'):
            raise cluster.ClusterError('CONTAINER_MPS_PIPE_NOT_JOB_PRIVATE')
        info = pipe.stat()
        if (not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or
                stat.S_IMODE(info.st_mode) != 0o700 or
                not (pipe / 'nvidia-cuda-mps-control.pid').is_file()):
            raise cluster.ClusterError('CONTAINER_MPS_PIPE_NOT_READY')
        mounts[pipe] = 'rw'
        env['CUDA_MPS_PIPE_DIRECTORY'] = str(pipe)
        env['CUDA_MPS_ACTIVE_THREAD_PERCENTAGE'] = str(
            actor['resources']['mps_active_thread_percentage'])
        limit = actor['parameters']['limit-device-memory-mib']
        env['CUDA_MPS_PINNED_DEVICE_MEM_LIMIT'] = f'{visibility}={limit}M'
    if any('\n' in value or '\r' in value for value in env.values()):
        raise cluster.ClusterError('CONTAINER_ENVIRONMENT_INVALID')
    # --env parses commas as assignment separators. A private env file preserves
    # an exact multi-GPU visibility string instead of silently changing it.
    descriptor, temporary = tempfile.mkstemp(prefix='.container-env-', dir=str(evidence))
    try:
        with os.fdopen(descriptor, 'w') as stream:
            stream.write(''.join(key + '=' + value + '\n' for key, value in sorted(env.items())))
        env_file = evidence / 'container.env'
        os.replace(temporary, env_file)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)
    command = [platform['apptainer'], 'exec', '--cleanenv', '--containall', '--no-eval',
               '--no-mount', 'hostfs,bind-paths',
               '--pwd', str(evidence), '--home', str(home) + ':' + str(home)]
    if gpu:
        command.append('--nv')
    command += ['--env-file', str(env_file)]
    if large_data_mount:
        source, target = large_data_mount
        # libc tmpfile() uses /tmp rather than the configured bulk-data path.
        # Keep the contained session's temporary files on this actor's disk,
        # independently of the explicit Core bulk-data mount.
        workdir = _canonical(source.parent / (source.name + '-session'))
        cluster._private_directory(workdir)
        command += ['--workdir', str(workdir),
                    '--bind', str(source) + ':' + str(target) + ':rw']
    else:
        command += job_workdir
    if journal_mount:
        parent, target = journal_mount
        command += ['--bind', str(parent) + ':' + str(target) + ':ro']
    overlays = _source_cache_overlays(config, actor['kind'] if actor is not None else None, actor)
    for path, mode in sorted(mounts.items(), key=lambda item: str(item[0])):
        command += ['--bind', str(overlays.get(path, path)) + ':' + str(path) + ':' + mode]
    command += [image, *workload]
    # Apptainer itself needs the host Slurm/GPU environment, but none of the
    # user's container override or loader variables may alter this invocation.
    available = os.sched_getaffinity(0)
    cpus = role_cpu_affinity(config, node, actor, args.management, available)
    if cpus is not None:
        os.sched_setaffinity(0, cpus)
        if os.sched_getaffinity(0) != cpus:
            raise cluster.ClusterError('CONTAINER_CPU_AFFINITY_MISMATCH')
        cluster.write_json(evidence / 'cpu-affinity.json', dict(
            boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
            role_id=role_id, available_cpus=sorted(available), bound_cpus=sorted(cpus)))
    os.execvpe(command[0], command, host_env)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--deployment', required=True, type=Path)
    parser.add_argument('--boot-id', required=True)
    parser.add_argument('--configuration-sha256', required=True)
    parser.add_argument('--release-sha256', required=True)
    role = parser.add_mutually_exclusive_group(required=True)
    role.add_argument('--actor')
    role.add_argument('--management', choices=('nfd', 'nfdc', 'gpu-probe', 'oracle'))
    parser.add_argument('--node')
    parser.add_argument('--phase-id')
    parser.add_argument('--timeout', type=float, default=300)
    parser.add_argument('--debug', action='store_true')
    parser.add_argument('--timing', action='store_true')
    parser.add_argument('--model-reference', action='store_true')
    parser.add_argument('--model-reference-source', type=Path)
    parser.add_argument('--deepseek-reference-index', type=Path)
    parser.add_argument('--deepseek-diagnostic', action='store_true')
    wan = parser.add_mutually_exclusive_group()
    wan.add_argument('--wan-fixture', type=Path)
    wan.add_argument('--wan-reference', type=Path, nargs=3,
                     metavar=('REFERENCE', 'WORKLOAD', 'INITIAL'))
    wan.add_argument('--wan-conditioned-reference', type=Path, nargs=3,
                     metavar=('REFERENCE', 'WORKLOAD', 'INITIAL'))
    parser.add_argument('--require-fixed-role-conversation', nargs=2, type=int,
                        metavar=('INPUT_TOKENS', 'OUTPUT_TOKENS'))
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args(argv)
    if not math.isfinite(args.timeout) or args.timeout <= 0 or (args.management and not args.node):
        parser.error('finite positive timeout and management node are required')
    if args.require_fixed_role_conversation and (
            args.management != 'oracle' or min(args.require_fixed_role_conversation) < 1):
        parser.error('positive fixed token counts require management oracle')
    def terminate(signum, frame):
        raise KeyboardInterrupt('SIGTERM')

    handler = signal.signal(signal.SIGTERM, terminate)
    try:
        try:
            execute(args)
        except (cluster.ClusterError, TrustResourceError, ValueError, OSError,
                subprocess.SubprocessError, KeyboardInterrupt) as error:
            parser.exit(1, describe_failure(error) + '\n')
    finally:
        signal.signal(signal.SIGTERM, handler)


if __name__ == '__main__':
    main()
