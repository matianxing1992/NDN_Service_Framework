"""Read-only deployment configuration checks and native JSON path translation.

This module does not authorize actors, plan inference, create runtime state or
probe remote credentials. Native runtime admission remains authoritative.
"""

from __future__ import annotations

import configparser
import copy
import hashlib
import ipaddress
import json
import math
import os
import re
import runpy
import stat
from pathlib import Path

from .allocation_topology import DIGEST, PROCESS_ID

REPO_BENCHMARK_AUTHENTICATION = 'manifest'
REPO_BENCHMARK_FILE_SIZES = (500_000_000, 20_000_000_000)
REPO_BENCHMARK_SOURCE_RECIPE = 'shake256-v1'

REPO_MANIFEST_BENCHMARK_OPTIONS = {
    'manifest-segment-bytes': (('7000', '8400'), None),
    'manifest-group-segments': (('2048', '2560', '3840'), 'write'),
    'manifest-write-slots': (('3', '5'), 'write'),
    'manifest-insert': (('indexed', 'compact'), 'write'),
    'manifest-read-pipeline': (('serial', 'paired', 'quad'), 'read'),
    'manifest-read-total-window': (('32', '48', '64'), 'read'),
    'manifest-owner-claims': (('selected', 'targeted'), 'read'),
}


def _native_assembly_limit_ms():
    """Operator ceiling for local experiment assembly budgets (default one hour)."""
    raw = os.environ.get("NDNSF_DI_MAX_GRANT_TTL_MS")
    if not raw:
        return 3600000
    try:
        value = int(raw)
    except ValueError:
        return 3600000
    return min(max(value, 1), 86400000)


def invalid_repo_manifest_benchmark_option(options, phase):
    if phase != 'read' and options.get('manifest-segment-bytes') == '8400':
        return 'manifest-segment-bytes'
    for option, (choices, phase_limit) in REPO_MANIFEST_BENCHMARK_OPTIONS.items():
        if option in options and (options[option] not in choices or
                (phase_limit is not None and phase not in (phase_limit, 'write-read'))):
            return option
    return None


REPO_MANIFEST_SERVER_OPTIONS = {
    'manifest-fetch-window': 4096,
    'manifest-source-window': 4096,
    'manifest-handler': ('shared', 'reserved'),
    'manifest-fetch-face': ('shared', 'dedicated'),
    'manifest-spool': ('file', 'bounded-memory'),
}


class DeploymentConfigError(ValueError):
    pass


GGUF_REQUESTER_INDEX_PATHS = ('gguf_material_index', 'gguf_role_index')
GGUF_REQUESTER_METADATA_DIRECTORY = 'gguf_metadata_directory'


def uses_local_gguf(requester):
    catalog = requester.get('catalog')
    splitter = catalog.get('splitter') if isinstance(catalog, dict) else None
    return isinstance(splitter, dict) and splitter.get('kind') == 'DEEPSEEK_V41_GGUF'


def uses_gguf_folder(requester):
    catalog = requester.get('catalog')
    splitter = catalog.get('splitter') if isinstance(catalog, dict) else None
    return isinstance(splitter, dict) and splitter.get('kind') == 'GGUF_FOLDER'


# A controller accepts a run-scoped revocation, which is how a qualification run turns a rollover
# from a unit-test scenario into something a deployment actually performs.
ROLLOVER_PARAMETERS = ('revoke-trigger-file', 'revoke-kind', 'revoke-identity',
                       'revoke-service', 'revoke-attribute', 'signer-handoff-file')


def _fail(field, reason):
    raise DeploymentConfigError(f"DEPLOYMENT_CONFIG_INVALID:{field}:{reason}")


def _object(value, field, allowed=None, required=()):
    if not isinstance(value, dict):
        _fail(field, "expected object")
    if allowed is not None and value.keys() - set(allowed):
        _fail(field, "unknown fields " + ",".join(sorted(value.keys() - set(allowed))))
    if set(required) - value.keys():
        _fail(field, "missing fields " + ",".join(sorted(set(required) - value.keys())))
    return value


def _string(value, field):
    if not isinstance(value, str) or not value or any(ord(c) < 32 for c in value):
        _fail(field, "expected nonempty text without control characters")
    return value


def _identifier(value, field):
    if not PROCESS_ID.fullmatch(_string(value, field)) or len(value) > 128:
        _fail(field, "invalid identifier")
    return value


def _validate_egress(rows, topology, requester):
    field = "platform.egress"
    # Each physical link can contribute at most two distinct directions.
    if not isinstance(rows, list) or not rows:
        _fail(field, "expected a non-empty list of directed links")
    links = {frozenset(key.split(':')) for key in topology.options('links')}
    seen = set()
    for row in rows:
        required = {"from", "to", "mbps", "delay_us", "queue_packets"}
        _object(row, field, required | {"next_mbps", "jitter_us", "loss_percent"}, required)
        pair = tuple(_identifier(row[k], field) for k in ("from", "to"))
        if pair[0] == pair[1] or pair in seen or frozenset(pair) not in links:
            _fail(field, "expected a unique direct link in this topology")
        seen.add(pair)
        for key, maximum in (("mbps", 1000), ("delay_us", 100000),
                             ("queue_packets", 4096), ("next_mbps", 1000)):
            if key in row and _integer(row[key], field + "." + key) > maximum:
                _fail(field, "link parameter exceeds bound")
        # Optional netem jitter and loss for directional link shaping. A zero
        # jitter is harmless and keeps the existing defaults unchanged when the
        # fields are absent. tc accepts loss percentages in [0, 100].
        if "jitter_us" in row and _integer(row["jitter_us"], field + ".jitter_us", 0) > 100000:
            _fail(field, "link parameter exceeds bound")
        if "loss_percent" in row:
            _number(row["loss_percent"], field + ".loss_percent", 0, 100)
        if "next_mbps" in row and _object(requester.get("request", {}), "request").get(
                "independent_requests") is not True:
            _fail(field, "switching links requires two independent requests")


def _integer(value, field, minimum=1):
    if type(value) is not int or value < minimum:
        _fail(field, f"expected integer >= {minimum}")
    return value


def _number(value, field, minimum=None, maximum=None):
    if (isinstance(value, bool) or not isinstance(value, (int, float)) or
            not math.isfinite(value)):
        _fail(field, "expected finite number")
    if minimum is not None and value < minimum:
        _fail(field, f"expected number >= {minimum}")
    if maximum is not None and value > maximum:
        _fail(field, f"expected number <= {maximum}")
    return value


# Spec 295 adaptive splitter catalog fields. The native planner owns layout
# derivation; configuration only rejects a malformed profile before launch.
ADAPTIVE_SCORE_MODE = "request-cost-v2"
CALIBRATION_SCHEMAS = ("ndnsf-di-cpu-calibration-v1", "ndnsf-di-cpu-calibration-v2",
                       "ndnsf-di-hetero-calibration-v1")
LAYER_RESOURCE_PROFILE_KEYS = frozenset({
    "layers", "hidden", "vocab", "weight_bytes", "embedding_bytes",
    "kv_bytes_per_token", "kv_bytes_at_ref_context", "ref_context_tokens",
    "activation_bytes", "workspace_bytes", "transient_bytes"})
LAYER_RESOURCE_REQUIRED = (
    "layers", "hidden", "vocab", "weight_bytes", "embedding_bytes",
    "activation_bytes", "workspace_bytes", "transient_bytes")


def _validate_calibration_content(path, field):
    """Reject an unknown calibration schema before native admission parses it."""
    try:
        content = json.loads(path.read_bytes())
    except (UnicodeError, json.JSONDecodeError, RecursionError):
        _fail(field, "malformed calibration JSON")
    if not isinstance(content, dict):
        _fail(field, "expected calibration object")
    if "schema" in content and content["schema"] not in CALIBRATION_SCHEMAS:
        _fail(field, "unsupported calibration schema")


def _validate_layer_resource_profile(profile, field):
    profile = _object(profile, field, LAYER_RESOURCE_PROFILE_KEYS)
    for key in LAYER_RESOURCE_REQUIRED:
        if key not in profile:
            _fail(field, "missing fields " + key)
    _integer(profile["layers"], field + ".layers")
    for key in LAYER_RESOURCE_REQUIRED[1:]:
        _integer(profile[key], field + "." + key, 0)
    if "kv_bytes_per_token" in profile:
        _integer(profile["kv_bytes_per_token"], field + ".kv_bytes_per_token", 0)
    elif "kv_bytes_at_ref_context" in profile and "ref_context_tokens" in profile:
        _integer(profile["kv_bytes_at_ref_context"], field + ".kv_bytes_at_ref_context", 0)
        _integer(profile["ref_context_tokens"], field + ".ref_context_tokens")
    else:
        _fail(field, "requires kv_bytes_per_token or kv_bytes_at_ref_context with ref_context_tokens")


def _boolean(value, field):
    if type(value) is not bool:
        _fail(field, "expected boolean")
    return value


def _array(value, field, nonempty=False):
    if not isinstance(value, list) or (nonempty and not value):
        _fail(field, "expected " + ("nonempty " if nonempty else "") + "array")
    return value


def _name(value, field):
    # Reuse the declared python-ndn wire codec, not a second NDN Name parser.
    from ndn.encoding import Name

    if not _string(value, field).startswith("/") or value == "/":
        _fail(field, "expected non-root absolute NDN Name")
    try:
        return bytes(Name.to_bytes(Name.from_str(value)))
    except (ValueError, IndexError, TypeError):
        _fail(field, "invalid NDN Name")


def _pairs(items):
    result = {}
    for key, value in items:
        if key in result:
            _fail(key, "duplicate JSON key")
        result[key] = value
    return result


# Full video catalogs and installed stack ledgers are legitimate large operator
# inputs. Keep a finite file bound, including the enclosing runtime settings.
MAX_JSON_BYTES = 128 * 1024 * 1024


def _read_json(path):
    if not path.is_file():
        _fail("config", "expected regular JSON file")
    with path.open("rb") as stream:
        raw = stream.read(MAX_JSON_BYTES + 1)
    if len(raw) > MAX_JSON_BYTES:
        _fail("config", f"JSON exceeds {MAX_JSON_BYTES // (1024 * 1024)} MiB")
    try:
        return json.loads(raw, object_pairs_hook=_pairs)
    except (UnicodeError, json.JSONDecodeError, RecursionError):
        _fail("config", "malformed JSON")


def _digest_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def provider_recipient_map(path, identity):
    """Select this Provider's file reference; native code admits the key material."""
    source = Path(path)
    mapping = _object(_read_json(source), "provider.recipient-key-map")
    expected = _name(identity, "provider.identity")
    names = set()
    selected = None
    for name, value in mapping.items():
        wire = _name(name, "provider.recipient-key-map.identity")
        if wire in names:
            _fail("provider.recipient-key-map", "duplicate canonical Provider identity")
        names.add(wire)
        value = _string(value, "provider.recipient-key-map.path")
        if wire == expected:
            selected = (source.parent / value).resolve()
    if selected is None:
        _fail("provider.recipient-key-map", "configured Provider has no recipient key")
    if not selected.is_file() or not os.access(selected, os.R_OK):
        _fail("provider.recipient-key-map", "recipient private key file is unavailable")
    # Retain the actor's configured spelling. Native admission compares Names,
    # independently of the process's chosen URI display format.
    return {identity: str(selected)}


def _bind(target, key, expected, field, name=False):
    if key in target:
        matches = (_name(target[key], field) == _name(expected, field)
                   if name else target[key] == expected)
        if not matches:
            _fail(field, "conflicts with common deployment binding")
    target[key] = expected


def provider_cache_path(cache_root, identity):
    """Project a stable cache purpose from the full canonical Provider Name."""
    digest = hashlib.sha256(_name(identity, 'provider.identity')).hexdigest()
    return str(Path(cache_root) / ('provider-' + digest))


def actor_file_keyring(config, actor):
    """Select the local secret-file path owned by the Controller or Requester."""
    if actor['kind'] in ('controller', 'requester') and not actor.get('external', False):
        return actor.get('file_keyring', config['security'].get('file_keyring'))
    return None


def preparation_deployment(config):
    """Project prepare intent before inference-only inputs are validated."""
    result = copy.deepcopy(config)
    result['operation'] = 'prepare'
    requester = _object(result['requester'], 'requester')
    model_input = _object(requester.get('model_input', {}), 'requester.model_input')
    publish_only = model_input.get('mode') == 'publish-stored'
    excluded = {'provider', 'artifact-authority'} if publish_only else {'provider'}
    result['actors'] = [actor for actor in _array(result['actors'], 'actors')
                        if _string(_object(actor, 'actor').get('kind'), 'actor.kind') not in excluded]
    for node in _array(result['nodes'], 'nodes', True):
        _object(node, 'node')
        node['gpu_devices'] = []
    for actor in result['actors']:
        if not _boolean(actor.get('external', False), 'actor.external'):
            _object(actor.get('resources'), 'actor.resources')['gpu_devices'] = []
    platform = _object(result['platform'], 'platform')
    if platform.get('kind') == 'slurm-apptainer':
        platform.pop('gguf_shard_source', None)
        slurm = _object(platform.get('slurm'), 'platform.slurm')
        _object(slurm.get('gpu'), 'platform.slurm.gpu')['count'] = 0
    request = _object(requester.setdefault('request', {}), 'requester.request')
    request.pop('provider_names', None)
    request.pop('preferred_providers_by_role', None)
    requester.pop('fixed_placement', None)
    if publish_only:
        result['model'] = {}
        result['artifact_authority'] = {}
        for key in ('turns', 'grant', 'offer_admission', 'conversation', 'kv_handoff',
                    'test_stream_barrier', 'test_handoff_barrier', 'test_network_barrier'):
            requester.pop(key, None)
        for key in ('options_file', 'placement_strategy', 'placement_score_mode',
                    'independent_requests', 'workload'):
            request.pop(key, None)
    return result


def is_split_wan_host(config):
    if (config['platform']['kind'] != 'host' or
            'wan_generation' not in config.get('requester', {})):
        return False
    actors = config['actors']
    providers = [actor for actor in actors if actor['kind'] == 'provider']
    return (any(actor['external'] for actor in actors if actor['kind'] == 'controller') and
            all(actor['external'] for actor in actors if actor['kind'] == 'artifact-authority') and
            any(provider['external'] for provider in providers) and
            any(not provider['external'] and
                provider['parameters'].get('offer-backend') == 'onnxruntime-cpu' and
                not provider['resources']['gpu_devices'] for provider in providers))


def load_deployment(path, *, prepare_only=False):
    """Return normalized management/native inputs; never mutate the filesystem."""
    source = Path(path).resolve(strict=True)
    config = _object(_read_json(source), "deployment", {
        "schema", "deployment_id", "release", "platform", "nodes", "actors",
        "network", "security", "storage", "model", "requester", "artifact_authority", "operation",
        "repo_benchmark", "service_window_seconds", "requester_edge",
    }, {"schema", "deployment_id", "release", "platform", "nodes", "actors",
        "network", "security", "storage", "model", "requester", "artifact_authority"})
    if config["schema"] != "ndnsf-di-deployment-v1":
        _fail("schema", "unsupported schema")
    _identifier(config["deployment_id"], "deployment_id")
    if prepare_only:
        config = preparation_deployment(config)
    if config.get('operation', 'run') not in ('run', 'prepare', 'cache-prepare', 'repo-benchmark'):
        _fail('operation', 'expected run, prepare, cache-prepare or repo-benchmark')
    benchmark = config.get('operation') == 'repo-benchmark'
    if benchmark:
        # Freeze the source size and phase count together with transport settings.
        spec = _object(config.get('repo_benchmark'), 'repo_benchmark',
                       {"source", "sha256", "bytes", "repetitions", "authentication", "source_recipe",
                        *REPO_MANIFEST_BENCHMARK_OPTIONS},
                       {"source", "sha256", "bytes", "repetitions"})
        if spec.setdefault('authentication',
                           REPO_BENCHMARK_AUTHENTICATION) != REPO_BENCHMARK_AUTHENTICATION:
            _fail('repo_benchmark.authentication', 'requires signed manifest authentication')
        invalid = invalid_repo_manifest_benchmark_option(spec, 'write-read')
        if invalid is not None:
            _fail('repo_benchmark.' + invalid, 'invalid manifest benchmark option')
        if 'manifest-read-total-window' in spec and 'manifest-read-pipeline' not in spec:
            _fail('repo_benchmark.manifest-read-total-window', 'requires manifest-read-pipeline')
        source_path = _string(spec['source'], 'repo_benchmark.source')
        if not Path(source_path).is_absolute() or ".." in Path(source_path).parts:
            _fail('repo_benchmark.source', 'requires an absolute compute-node path')
        if not re.fullmatch(r'[0-9a-f]{64}', _string(spec['sha256'], 'repo_benchmark.sha256')):
            _fail('repo_benchmark.sha256', 'expected lowercase SHA-256')
        size = _integer(spec['bytes'], 'repo_benchmark.bytes', 1)
        if size not in REPO_BENCHMARK_FILE_SIZES:
            _fail('repo_benchmark.bytes', 'expected 500000000 or 20000000000 bytes')
        if _integer(spec['repetitions'], 'repo_benchmark.repetitions', 1) not in (1, 3):
            _fail('repo_benchmark.repetitions', 'expected one or three rounds')
    requester_input = _object(config['requester'], 'requester')
    model_input = _object(requester_input.get('model_input', {}), 'requester.model_input')
    publish_only = config.get('operation') == 'prepare' and model_input.get('mode') == 'publish-stored'
    platform = _object(config["platform"], "platform", {
        "kind", "sif", "sif_sha256", "sif_source", "build_record", "apptainer", "slurm",
        "topology", "topology_sha256", "egress", "forwarder", "mtu", "source_cache_payloads", "source_cache_objects",
        "gguf_shard_source", "uplink"}, {"kind"})
    if not isinstance(platform["kind"], str) or platform["kind"] not in (
            "host", "minindn", "slurm-apptainer"):
        _fail("platform.kind", "unsupported platform")
    if 'service_window_seconds' in config:
        if platform['kind'] == 'host' or config.get('operation', 'run') != 'run':
            _fail('service_window_seconds', 'requires a Slurm inference deployment or a MiniNDN peer')
        _integer(config['service_window_seconds'], 'service_window_seconds', 1)
    namespaced = platform["kind"] == "minindn"
    local = platform["kind"] != "slurm-apptainer"
    if benchmark and 'source_recipe' in spec:
        if (local or spec['source_recipe'] != REPO_BENCHMARK_SOURCE_RECIPE or
                Path('/tmp') not in Path(source_path).parents):
            _fail('repo_benchmark.source_recipe',
                  'requires shake256-v1 and a Slurm allocation-local source under /tmp')
    if platform["kind"] == "host" and platform.keys() != {"kind"}:
        _fail("platform", "host cannot declare container/scheduler inputs")
    fast_nodes = platform.get('forwarder') == 'fast'
    if 'forwarder' in platform and (not namespaced or not fast_nodes or benchmark):
        _fail("platform.forwarder", "fast requires a MiniNDN inference deployment")
    if 'mtu' in platform and (
            not namespaced or _integer(platform['mtu'], 'platform.mtu', 68) > 65535):
        _fail('platform.mtu', 'expected a MiniNDN IPv4 interface MTU of 68..65535')
    if namespaced and platform.keys() - {"egress", "forwarder", "mtu", "uplink"} != {"kind", "topology", "topology_sha256"}:
        _fail("platform", "minindn requires kind, topology and topology_sha256")
    if not local and platform.keys() & {"topology", "topology_sha256", "egress"}:
        _fail("platform", "Slurm cannot declare MiniNDN inputs")
    read_paths = {source}

    def resolve(value, field, *, control=False, exists=False, directory=False, optional=False):
        candidate = Path(_string(value, field))
        if not local and not control:
            if not candidate.is_absolute() or str(candidate).startswith('//') or ".." in candidate.parts:
                _fail(field, "node/runtime path must be absolute without parent traversal")
            if exists and not directory:
                read_paths.add(candidate)
            return str(candidate)
        candidate = source.parent / candidate
        if field.endswith(('.model_input.private_handle_file',
                           '.model_input.preparation_state_file')) and any(
                item.is_symlink() for item in (candidate, *candidate.parents)):
            _fail(field, 'private file path must not use symlinks')
        candidate = candidate.resolve()
        if exists and (not optional or candidate.exists()) and not (
                candidate.is_dir() if directory else candidate.is_file()):
            _fail(field, "required input is unavailable")
        if exists and (not optional or candidate.exists()) and not os.access(
                candidate, os.R_OK | (os.X_OK if directory else 0)):
            _fail(field, "required input is unreadable")
        if directory and candidate.exists() and not candidate.is_dir():
            _fail(field, "expected directory path")
        if exists and not directory:
            read_paths.add(candidate)
        return str(candidate)

    topology_hosts = set()
    if namespaced:
        platform['topology'] = resolve(platform['topology'], 'platform.topology', exists=True)
        expected = _string(platform['topology_sha256'], 'platform.topology_sha256')
        if not DIGEST.fullmatch(expected) or 'sha256:' + _digest_file(
                Path(platform['topology'])) != expected:
            _fail('platform.topology_sha256', 'topology digest mismatch')
        topology = configparser.ConfigParser(delimiters=' ', allow_no_value=True)
        try:
            topology.read(platform['topology'])
            if not topology.has_section('links'):
                _fail('platform.topology', 'missing links section')
            for key in topology.options('nodes'):
                host = _identifier(key.split(':', 1)[0], 'platform.topology.node')
                if host in topology_hosts:
                    _fail('platform.topology', 'duplicate host')
                topology_hosts.add(host)
            if "egress" in platform:
                _validate_egress(platform["egress"], topology, requester_input)
            if (any("next_mbps" in row for row in platform.get("egress", [])) !=
                    ("test_network_barrier" in requester_input)):
                _fail("platform.egress", "switch and network barrier must be configured together")
        except (configparser.Error, UnicodeError) as error:
            _fail('platform.topology', str(error))

    if not local:
        _object(platform, "platform", required={"sif", "sif_sha256", "build_record", "apptainer", "slurm"})
        if 'gguf_shard_source' in platform:
            field = 'platform.gguf_shard_source'
            if not uses_local_gguf(requester_input) or config.get('operation', 'run') != 'run':
                _fail(field, 'requires a GGUF inference deployment')
            limits = _object(requester_input.get('limits'), 'requester.limits')
            _integer(limits.get('max_source_bytes'), 'requester.limits.max_source_bytes')
            platform['gguf_shard_source'] = resolve(platform['gguf_shard_source'], field,
                                                    directory=True)
        sif_source = platform.get('sif_source', 'shared')
        if sif_source not in ('shared', 'job-tmp'):
            _fail('platform.sif_source', 'expected shared or job-tmp')
        for key in ("source_cache_payloads", "source_cache_objects"):
            if key not in platform:
                continue
            field = "platform." + key
            if model_input.get("mode") != "source-cache" and 'service_window_seconds' not in config:
                _fail(field, "requires source-cache model input or an external Requester window")
            platform[key] = resolve(platform[key], field, directory=True)
        for key in ("build_record", "apptainer"):
            platform[key] = resolve(platform[key], "platform." + key, control=True, exists=True)
        if sif_source == 'job-tmp':
            image = Path(resolve(platform['sif'], 'platform.sif'))
            if Path('/tmp') not in image.parents:
                _fail('platform.sif', 'job-tmp source must be beneath /tmp')
            platform['sif'] = str(image)
            read_paths.add(image)
        else:
            platform['sif'] = resolve(platform['sif'], 'platform.sif', control=True, exists=True)
        if not DIGEST.fullmatch(_string(platform["sif_sha256"], "platform.sif_sha256")):
            _fail("platform.sif_sha256", "expected sha256 digest")
        # Reuse the exact wrapper admission implementation shipped in this wheel.
        # Full verification here replaces the previous image-only hash pass.
        validator_path = (Path(__file__).parent / '_container/adapters/slurm-apptainer/scripts'
                          / 'validate-local-sif-build-record.py')
        validator = runpy.run_path(str(validator_path))
        _read_json(Path(platform['build_record']))
        try:
            image = validator['validate'](platform['build_record'], platform['sif'],
                                          platform['sif_sha256'], verify_sif_hash=sif_source == 'shared',
                                          purpose='deployment')
        except (validator['BuildRecordError'], OSError) as error:
            _fail('platform.build_record', str(error))
        if uses_local_gguf(requester_input):
            if not image['ggufMaterialIndex']:
                _fail('platform.build_record', 'local GGUF requires the native index in the installed SIF')
            resources = requester_input['catalog']['splitter'].get('resources_by_role', {})
            if isinstance(resources, dict) and any(
                    isinstance(profile, dict) and isinstance(profile.get('backends'), list) and
                    'deepseek-v41-gguf-cuda' in profile['backends'] for profile in resources.values()):
                if not image['ggufCudaSdk']:
                    _fail('platform.build_record', 'CUDA GGUF requires the linked GGML SDK in the installed SIF')
        slurm = _object(platform["slurm"], "platform.slurm", {
            "jobName", "partition", "account", "qos", "wallTime", "nodes", "tasksPerNode",
            "cpusPerTask", "memory", "gpu"},
            {"partition", "account", "wallTime", "tasksPerNode", "cpusPerTask", "memory", "gpu"})
        for key in ("jobName", "partition", "account", "qos", "wallTime", "memory"):
            if key in slurm:
                _string(slurm[key], "platform.slurm." + key)
        for key in ("nodes", "tasksPerNode", "cpusPerTask"):
            if key in slurm:
                _integer(slurm[key], "platform.slurm." + key)
        gpu = _object(slurm["gpu"], "platform.slurm.gpu", {"type", "count"}, {"count"})
        if "type" in gpu:
            _string(gpu["type"], "platform.slurm.gpu.type")
        _integer(gpu["count"], "platform.slurm.gpu.count", 0)

    release = _object(config["release"], "release", {"prefix", "manifest"}, {"prefix", "manifest"})
    release["prefix"] = resolve(release["prefix"], "release.prefix", exists=local, directory=True)
    release["manifest"] = resolve(release["manifest"], "release.manifest", control=True, exists=True)
    ledger = _object(_read_json(Path(release["manifest"])), "release.manifest")
    if ledger.get("schema") != 1 or not isinstance(ledger.get("files"), dict):
        _fail("release.manifest", "unsupported installer ledger")

    security = _object(config["security"], "security", {
        "trust_schema", "controller_certificate", "controller_policy", "file_keyring",
        "controller_min_version", "controller_recovery_checkpoint",
        "controller_recovery_import_sha256", "controller_recovery_import_witness_sha256",
        "controller_recovery_bootstrap", "controller_policy_lease_ms",
        "controller_policy_max_lease_ms", "controller_policy_clock_skew_ms",
        # A rollover fixture has to let the Provider notice a revocation while the Requester keeps
        # using its cached policy; one shared lease forces both to expire on the same schedule.
        "requester_policy_max_lease_ms", "provider_policy_max_lease_ms",
        "requester_policy_revalidation_period_ms", "provider_policy_revalidation_period_ms"},
        {"trust_schema", "controller_certificate"})
    if "controller_min_version" in security:
        field = "security.controller_min_version"
        version = _string(security["controller_min_version"], field)
        if (not re.fullmatch(r"[1-9][0-9]{0,19}:[1-9][0-9]{0,19}", version)
                or any(int(part) >= 2**64 for part in version.split(":"))):
            _fail(field, "expected nonzero uint64 generation:epoch")
    checkpoint_field = "security.controller_recovery_checkpoint"
    if "controller_recovery_checkpoint" in security:
        value = _string(security["controller_recovery_checkpoint"], checkpoint_field)
        if Path(value).name in ("", ".", "..") or value.endswith("/"):
            _fail(checkpoint_field, "expected a checkpoint file path")
        security["controller_recovery_checkpoint"] = resolve(value, checkpoint_field)
    imports = ("controller_recovery_import_sha256", "controller_recovery_import_witness_sha256")
    for name in imports:
        if name in security:
            field = "security." + name
            digest = _string(security[name], field)
            if "controller_recovery_checkpoint" not in security or not re.fullmatch(
                    r"sha256:[0-9a-f]{64}", digest):
                _fail(field, "expected a trusted SHA-256 receipt and a recovery checkpoint")
    if "controller_recovery_bootstrap" in security:
        field = "security.controller_recovery_bootstrap"
        if _boolean(security["controller_recovery_bootstrap"], field) and (
                "controller_recovery_checkpoint" not in security or
                any(name in security for name in imports) or
                "controller_min_version" in security):
            _fail(field, "requires a checkpoint and no recovery import or version floor")
    if "controller_policy_lease_ms" in security:
        field = "security.controller_policy_lease_ms"
        if _integer(security["controller_policy_lease_ms"], field, 5000) > 300000:
            _fail(field, "expected integer <= 300000")
    if "controller_policy_max_lease_ms" in security:
        field = "security.controller_policy_max_lease_ms"
        if _integer(security["controller_policy_max_lease_ms"], field, 5000) > 300000:
            _fail(field, "expected integer <= 300000")
    for role in ("requester", "provider"):
        # The dict keys carry no "security." prefix; keep the prefix only in the diagnostic name.
        lease_name = role + "_policy_max_lease_ms"
        if lease_name in security:
            lease_field = "security." + lease_name
            if _integer(security[lease_name], lease_field, 5000) > 300000:
                _fail(lease_field, "expected integer <= 300000")
        period_name = role + "_policy_revalidation_period_ms"
        if period_name in security:
            period_field = "security." + period_name
            if _integer(security[period_name], period_field, 1000) > 600000:
                _fail(period_field, "expected integer <= 600000")
    if "controller_policy_clock_skew_ms" in security:
        field = "security.controller_policy_clock_skew_ms"
        if _integer(security["controller_policy_clock_skew_ms"], field, 0) > 1000:
            _fail(field, "expected integer <= 1000")
    if "file_keyring" in security:
        # Older deployments use this path for both secret owners.
        security["file_keyring"] = resolve(security["file_keyring"], "security.file_keyring",
                                           control=True, exists=True)
    model = _object(config["model"], "model", {"plan", "manifest", "tokenizer"},
                    () if config.get('operation') in ('prepare', 'repo-benchmark')
                    else {"plan", "manifest", "tokenizer"})
    for key in model:
        model[key] = resolve(model[key], "model." + key, exists=True)
    required_roots = {"state_root", "evidence_root", "scratch_root", "cache_root", "max_bytes"}
    job_repo = benchmark and not local
    storage = _object(config["storage"], "storage",
                      required_roots | {"repo_root", "actor_log_root"},
                      required_roots if job_repo else required_roots | {"repo_root"})
    if job_repo:
        # The benchmark restarts the Repo inside this one allocation. Long-lived
        # deployments must supply a durable root outside job scratch.
        storage.setdefault('repo_root', '/tmp/ndnsf-repo-' + config['deployment_id'])
    if local and "actor_log_root" in storage:
        _fail("storage.actor_log_root", "requires slurm-apptainer")
    _integer(storage["max_bytes"], "storage.max_bytes")
    roots = []
    for key in storage.keys() - {"max_bytes"}:
        storage[key] = resolve(storage[key], "storage." + key)
        candidate = Path(storage[key])
        if not local and (candidate == Path('/var/tmp') or Path('/var/tmp') in candidate.parents):
            _fail('storage.' + key, 'Slurm storage must not use /var/tmp')
        if candidate == Path("/") or any(
                candidate == other or candidate in other.parents or other in candidate.parents
                for other in roots):
            _fail("storage." + key, "storage roots must be disjoint and non-root")
        roots.append(candidate)
    if 'gguf_shard_source' in platform and Path('/tmp') not in Path(storage['scratch_root']).parents:
        _fail('storage.scratch_root', 'GGUF staging requires allocation-local storage under /tmp')

    nodes = {}
    nfd_endpoints = set()
    for node in _array(config["nodes"], "nodes", True):
        _object(node, "node", {"id", "host", "cpus", "gpu_devices", "nfd", "fast_tensor_port"},
                {"id", "host", "cpus", "nfd"})
        node_id = _identifier(node["id"], "node.id")
        if node_id in nodes:
            _fail("nodes", "duplicate node ID")
        _string(node["host"], "node.host")
        if platform['kind'] == 'host' and (node["host"] != "local" or nodes):
            _fail("nodes", "host platform requires one local node")
        if namespaced:
            _identifier(node['host'], 'node.host')
            if node['host'] not in topology_hosts or any(
                    node['host'] == previous['host'] for previous in nodes.values()):
                _fail('node.host', 'expected a distinct declared topology host')
        _integer(node["cpus"], "node.cpus")
        devices = _array(node.setdefault("gpu_devices", []), "node.gpu_devices")
        for device in devices:
            _string(device, "node.gpu_devices")
            if device.startswith("allocated:"):
                if local or not re.fullmatch(r"allocated:(?:[0-9]|[1-5][0-9]|6[0-3])", device):
                    _fail("node.gpu_devices", "allocation-relative device requires Slurm index 0-63")
                if int(device[len("allocated:"):]) >= platform["slurm"]["gpu"]["count"]:
                    _fail("node.gpu_devices", "allocation-relative index exceeds reservation")
        if len(set(devices)) != len(devices):
            _fail("node.gpu_devices", "duplicate device")
        nfd = _object(node["nfd"], "node.nfd",
                      {"mode", "socket", "address", "port", "cs_max_packets"},
                      {"mode", "socket", "address", "port"})
        if "cs_max_packets" in nfd:
            if not namespaced:
                _fail("node.nfd.cs_max_packets", "requires managed MiniNDN")
            _integer(nfd["cs_max_packets"], "node.nfd.cs_max_packets", 0)
        if not isinstance(nfd["mode"], str) or nfd["mode"] not in {"managed", "external"}:
            _fail("node.nfd.mode", "expected managed or external")
        nfd["socket"] = resolve(nfd["socket"], "node.nfd.socket")
        if not local and Path('/var/tmp') in (Path(nfd['socket']), *Path(nfd['socket']).parents):
            _fail('node.nfd.socket', 'Slurm endpoints must not use /var/tmp')
        if namespaced and (nfd['mode'] != 'managed' or any(
                nfd['socket'] == previous['nfd']['socket'] for previous in nodes.values())):
            _fail('node.nfd', 'MiniNDN requires managed NFDs with distinct local sockets')
        _string(nfd["address"], "node.nfd.address")
        if _integer(nfd["port"], "node.nfd.port") > 65535:
            _fail("node.nfd.port", "port exceeds 65535")
        if "fast_tensor_port" in node:
            port = _integer(node["fast_tensor_port"], "node.fast_tensor_port")
            if not namespaced or port > 65535 or port == nfd["port"]:
                _fail("node.fast_tensor_port", "requires a distinct MiniNDN UDP port")
        endpoint = (node["host"], nfd["address"], nfd["port"])
        if endpoint in nfd_endpoints:
            _fail("nodes", "duplicate NFD endpoint")
        nfd_endpoints.add(endpoint)
        nodes[node_id] = node

    if namespaced and {node['host'] for node in nodes.values()} != topology_hosts:
        _fail('nodes', 'declare every topology host, including forwarding-only hosts')

    actors = {}
    identities = set()
    homes = set()
    by_kind = {key: [] for key in ("controller", "artifact-authority", "requester", "provider", "repo")}
    reservations = {key: [] for key in nodes}
    for actor in _array(config["actors"], "actors", True):
        _object(actor, "actor", {"id", "kind", "identity", "external", "node",
                               "credential_home", "resources", "parameters", "file_keyring"},
                {"id", "kind", "identity"})
        actor_id = _identifier(actor["id"], "actor.id")
        identity = _name(actor["identity"], "actor.identity")
        if actor_id in actors or identity in identities:
            _fail("actors", "duplicate actor ID or canonical NDN identity")
        if not isinstance(actor["kind"], str) or actor["kind"] not in by_kind:
            _fail("actor.kind", "unsupported actor kind")
        external = _boolean(actor.setdefault("external", False), "actor.external")
        if external:
            if actor.keys() & {"node", "credential_home", "resources", "parameters", "file_keyring"}:
                _fail("actor", "external references cannot own process inputs")
        else:
            _object(actor, "actor", required={"node", "credential_home", "resources"})
            if not isinstance(actor["node"], str) or actor["node"] not in nodes:
                _fail("actor.node", "unknown node")
            actor["credential_home"] = resolve(actor["credential_home"], "actor.credential_home",
                                                exists=True, directory=True)
            if "file_keyring" in actor:
                if actor["kind"] not in ("controller", "requester"):
                    _fail("actor.file_keyring", "only Controller and Requester own these files")
                actor["file_keyring"] = resolve(actor["file_keyring"], "actor.file_keyring",
                                                 control=True, exists=True)
            home = (actor["node"], actor["credential_home"])
            if any((local or node == home[0]) and
                   (Path(previous) == Path(home[1]) or
                    Path(previous) in Path(home[1]).parents or
                    Path(home[1]) in Path(previous).parents)
                   for node, previous in homes):
                _fail("actor.credential_home", "owned actors require separate disjoint credential homes")
            homes.add(home)
            resources = _object(actor["resources"], "actor.resources", {
                "cpus", "gpu_devices", "allow_sharing", "mps_active_thread_percentage"}, {"cpus"})
            _integer(resources["cpus"], "actor.resources.cpus")
            _boolean(resources.setdefault("allow_sharing", False), "actor.resources.allow_sharing")
            devices = _array(resources.setdefault("gpu_devices", []), "actor.resources.gpu_devices")
            for device in devices:
                _string(device, "actor.resources.gpu_devices")
            if len(set(devices)) != len(devices) or not set(devices) <= set(nodes[actor["node"]]["gpu_devices"]):
                _fail("actor.resources.gpu_devices", "duplicate or unavailable node device")
            if "mps_active_thread_percentage" in resources:
                field = "actor.resources.mps_active_thread_percentage"
                percentage = _integer(resources["mps_active_thread_percentage"], field)
                if (local or actor["kind"] != "provider" or len(devices) != 1 or
                        not resources["allow_sharing"] or platform["slurm"]["gpu"]["count"] != 1 or
                        percentage > 100):
                    _fail(field, "requires a shared, one-GPU Slurm Provider with 1–100 percent")
            reservations[actor["node"]].append(resources)
            _object(actor.setdefault("parameters", {}), "actor.parameters")
        actors[actor_id] = actor
        identities.add(identity)
        by_kind[actor["kind"]].append(actor)
    for kind in ("controller", "requester"):
        if len(by_kind[kind]) != 1:
            _fail("actors", "requires exactly one " + kind)
    window_peers = ('requester', 'provider', 'repo') if 'requester_edge' in config else (
        'requester', 'provider')
    if 'service_window_seconds' in config and (
            not by_kind['requester'][0]['external'] or
            any(actor['external'] and actor['kind'] not in window_peers
                for actor in actors.values())):
        _fail('service_window_seconds', 'requires an external Requester and owned services')
    external_providers = [actor for actor in by_kind['provider'] if actor['external']]
    if 'service_window_seconds' in config and namespaced:
        if ('requester_edge' not in config or 'uplink' in platform or fast_nodes or
                not any(not a['external'] for a in by_kind['provider'])):
            _fail('service_window_seconds', 'requires a managed MiniNDN edge and owned Providers')
    elif 'service_window_seconds' in config and external_providers:
        if (len(external_providers) != 1 or 'requester_edge' not in config or
                not any(not actor['external'] for actor in by_kind['provider'])):
            _fail('service_window_seconds',
                  'external Provider requires one workstation Provider, an edge and owned Providers')
    secret_owners = [by_kind[kind][0] for kind in ("controller", "requester")]
    if any("file_keyring" in actor for actor in secret_owners):
        controller_ring, requester_ring = (actor_file_keyring(config, actor)
                                          for actor in secret_owners)
        if controller_ring and controller_ring == requester_ring:
            _fail("actor.file_keyring", "Controller and Requester require distinct files")
    if len(by_kind['artifact-authority']) > 1 or (
            not publish_only and not benchmark and len(by_kind['artifact-authority']) != 1):
        _fail('actors', 'requires exactly one artifact-authority except publish-only preparation')
    if by_kind["controller"][0]["external"]:
        if "controller_policy" in security:
            _fail("security.controller_policy", "external Controller cannot own policy inputs")
    elif "controller_policy" not in security:
        _fail("security.controller_policy", "owned Controller requires policy input")
    controller = by_kind["controller"][0]
    if "controller_policy_lease_ms" in security and controller["external"]:
        _fail("security.controller_policy_lease_ms", "requires an owned Controller")
    if (not controller["external"] and "controller_policy_max_lease_ms" in security and
            security.get("controller_policy_lease_ms", 60000) >
            security["controller_policy_max_lease_ms"]):
        _fail("security.controller_policy_max_lease_ms", "below the configured issuer lease")
    # A role limit below the Controller's issuance window rejects every signed status: the native side
    # refuses a status whose validity exceeds the configured maximum lease. Cross-check each role the
    # launcher actually applies, not just the shared field.
    issuer_lease = security.get("controller_policy_lease_ms", 60000)
    for role in ("requester", "provider"):
        # The prefixed name belongs to the diagnostic, not to the lookup: keying the dict with
        # "security.<field>" made this check a no-op.
        role_key = role + "_policy_max_lease_ms"
        role_field = "security." + role_key
        if not controller["external"] and role_key in security and \
                security[role_key] < issuer_lease:
            _fail(role_field, "below the configured issuer lease")
    if "controller_recovery_checkpoint" in security and (
            controller["external"] or not actor_file_keyring(config, controller)):
        _fail(checkpoint_field, "an owned Controller with a keyring is required")
    for key in ("trust_schema", "controller_certificate", "controller_policy", "file_keyring"):
        if key in security:
            security[key] = resolve(security[key], "security." + key, exists=True)
    if ((not by_kind["provider"] and config.get('operation') not in ('prepare', 'cache-prepare', 'repo-benchmark')) or
            len(by_kind["repo"]) > 1):
        _fail("actors", "requires providers and at most one Repo")
    if config.get('operation') in ('prepare', 'cache-prepare') and (by_kind['provider'] or
            any(node['gpu_devices'] for node in nodes.values()) or
            any(actor.get('resources', {}).get('gpu_devices') for actor in actors.values()) or
            (platform['kind'] == 'slurm-apptainer' and platform['slurm']['gpu']['count'])):
        _fail('operation', 'prepare cannot launch Providers or reserve GPUs')
    for node_id, rows in reservations.items():
        forwarder_cpus = int(not local and nodes[node_id]['nfd']['mode'] == 'managed')
        if forwarder_cpus + sum(row["cpus"] for row in rows) > nodes[node_id]["cpus"] and not all(
                row["allow_sharing"] for row in rows):
            _fail("actor.resources.cpus", "CPU overcommit requires explicit sharing by all actors; "
                  "managed Slurm NFD reserves one CPU")
        for device in nodes[node_id]["gpu_devices"]:
            owners = [row for row in rows if device in row["gpu_devices"]]
            if len(owners) > 1 and not all(row["allow_sharing"] for row in owners):
                _fail("actor.resources.gpu_devices", "shared device requires explicit sharing by all owners")
    fast = [n for n in nodes.values() if "fast_tensor_port" in n]
    if fast_nodes:
        if fast or any(n['nfd'].get('cs_max_packets', 0) > 65536 for n in nodes.values()):
            _fail("platform.forwarder", "fast needs a single forwarder and at most 65536 CS entries")
        # Static multicast is loop-free on trees. Do not silently flood cyclic graphs.
        if len(topology.options("links")) != len(nodes) - 1:
            _fail("platform.forwarder", "fast requires a tree topology")
    if fast:
        router = fast[0]
        providers = by_kind["provider"]
        leaves = {a.get("node") for a in providers if not a["external"]}
        links = {frozenset(key.split(':')) for key in topology.options("links")}
        if (len(fast) != 1 or not 2 <= len(providers) <= 64 or len(leaves) != len(providers)
                or any(a.get("node") == router["id"] for a in actors.values())
                or "fast." + router["id"] in actors
                or any(frozenset((router["host"], nodes[n]["host"])) not in links for n in leaves)):
            _fail("node.fast_tensor_port", "requires one router adjacent to distinct Provider leaves")
    if namespaced:
        rows = [row for group in reservations.values() for row in group]
        devices = {device for row in rows for device in row['gpu_devices']}
        for device in devices:
            owners = [row for row in rows if device in row['gpu_devices']]
            if len(owners) > 1 and not all(row['allow_sharing'] for row in owners):
                _fail('actor.resources.gpu_devices',
                      'MiniNDN shares one physical host; device sharing must be explicit')

    network = _object(config["network"], "network", {
        "group", "service", "artifact_service", "repo_service", "routes"},
        {"group", "service", "artifact_service"})
    for key in network.keys() - {"routes"}:
        _name(network[key], "network." + key)
    service_names = [_name(network[key], "network." + key)
                     for key in ("service", "artifact_service", "repo_service") if key in network]
    if len(set(service_names)) != len(service_names):
        _fail("network", "distinct services require distinct canonical Names")
    if by_kind["repo"] and "repo_service" not in network:
        _fail("network.repo_service", "Repo requires explicit service Name")
    for route in _array(network.setdefault("routes", []), "network.routes"):
        _object(route, "route", {"from", "to", "prefix"}, {"from", "to", "prefix"})
        if not isinstance(route["from"], str) or not isinstance(route["to"], str) or (
                route["from"] not in nodes or route["to"] not in nodes or route["from"] == route["to"]):
            _fail("route", "expected two distinct declared nodes")
        prefix = _name(route["prefix"], "route.prefix")
        if fast:
            from ndn.encoding import Name
            if any(Name.is_prefix(a["identity"] + "/NDNSF-DI/tensor", prefix)
                   for a in by_kind["provider"]):
                _fail("route.prefix", "conflicts with Fast tensor forwarding")

    local_providers = [a for a in by_kind['provider'] if not a['external']]
    repo_provisioned = bool(by_kind['repo']) and all(
        a['parameters'].get('selection-provisioned') is True and
        'cache-compatibility-source-dir' not in a['parameters'] for a in local_providers)
    if 'uplink' in platform:
        field = 'platform.uplink'
        spec = _object(platform['uplink'], field,
                       {'node', 'directory', 'port', 'configuration_sha256', 'release_sha256',
                        'deployment_id'},
                       {'node', 'directory', 'port', 'configuration_sha256', 'release_sha256'})
        if 'deployment_id' in spec:
            _identifier(spec['deployment_id'], field + '.deployment_id')
        gateway = _identifier(spec['node'], field + '.node')
        cache_mode = model_input.get('mode') == 'source-cache' and not by_kind['repo']
        repo_mode = (repo_provisioned and
                     model_input.get('mode') in ('source', 'stored') and 'repo_target' in model_input)
        if (not namespaced or fast_nodes or fast or gateway not in nodes or benchmark or
                any(a.get('node') == gateway for a in actors.values()) or
                not controller['external'] or not by_kind['artifact-authority'] or
                not by_kind['artifact-authority'][0]['external'] or
                by_kind['requester'][0]['external'] or not external_providers or
                ('deployment_id' not in spec and not any(not a['external'] for a in by_kind['provider'])) or
                not (cache_mode or repo_mode) or 'uplink' in actors):
            _fail(field, 'requires a MiniNDN workstation with source-cache or Repo and a dedicated NFD gateway')
        port = _integer(spec['port'], field + '.port', 1024)
        if port > 65535 or port == nodes[gateway]['nfd']['port']:
            _fail(field + '.port', 'expected distinct local TCP port')
        if any(not re.fullmatch('[a-f0-9]{64}', _string(spec[key], field + '.' + key))
               for key in ('configuration_sha256', 'release_sha256')):
            _fail(field, 'expected remote configuration and release SHA256')
        directory = Path(resolve(spec['directory'], field + '.directory', exists=True, directory=True))
        if (directory.stat().st_uid != os.geteuid() or directory.stat().st_mode & 0o077 or
                len(os.fsencode(directory / 'forward.sock')) >= 108 or
                not re.fullmatch(r'[A-Za-z0-9_./-]+', str(directory))):
            _fail(field, 'expected short private directory owned by the deployment user')
        spec['directory'] = str(directory)
        if network['routes']:
            _fail(field, 'external origins are derived from the actor list')

    if 'requester_edge' in config:
        field = 'requester_edge'
        if 'service_window_seconds' not in config:
            _fail(field, 'requires an external Requester window')
        keys = {'node', 'peer_ipv4'}
        if namespaced:
            keys.add('directory')
        edge = _object(config[field], field, keys, keys)
        node_id = _identifier(edge['node'], field + '.node')
        if node_id not in nodes or nodes[node_id]['nfd']['mode'] != 'managed':
            _fail(field + '.node', 'requires a managed allocation node')
        for key, value in (('peer_ipv4', edge['peer_ipv4']), ('listen_ipv4', nodes[node_id]['nfd']['address'])):
            try:
                address = ipaddress.IPv4Address(_string(value, field + '.' + key))
            except ValueError:
                _fail(field + '.' + key, 'expected IPv4 address')
            if address.is_unspecified or address.is_multicast:
                _fail(field + '.' + key, 'requires a unicast address')
        if namespaced:
            if (edge['peer_ipv4'] != '127.0.0.1' or nodes[node_id]['nfd']['address'] != '127.0.0.1'
                    or fast or network['routes'] or 'requester-edge' in actors
                    or any(a.get('node') == node_id for a in actors.values())):
                _fail(field, 'requires a dedicated loopback gateway with derived routes')
            directory = Path(resolve(edge['directory'], field + '.directory', exists=True, directory=True))
            info = directory.stat()
            if (info.st_uid != os.geteuid() or info.st_mode & 0o066 or
                    not re.fullmatch(r'[A-Za-z0-9_./-]+', str(directory)) or
                    len(os.fsencode(directory / 'edge.sock')) >= 108):
                _fail(field, 'expected a short deployment-owned directory without public read/write')
            edge['directory'] = str(directory)
            if not repo_provisioned and (by_kind['repo'] or any(
                    not a['parameters'].get('cache-compatibility-source-dir') for a in local_providers)):
                _fail(field, 'MiniNDN peer requires explicit local source caches or a Selection Repo')
        external_repos = [actor for actor in by_kind['repo'] if actor['external']]
        if external_repos and not repo_provisioned:
            _fail(field, 'an external Repo requires Selection-provisioned Providers')
        origins = [by_kind['requester'][0], *external_providers, *external_repos]
        for actor in ([] if namespaced else origins):
            prefix = actor['identity']
            wire = _name(prefix, field)
            routes = [row for row in network['routes'] if _name(row['prefix'], 'route.prefix') == wire]
            if any(row['to'] != node_id for row in routes):
                _fail(field, 'workstation identity routes must lead to the edge node')
            for sender in nodes.values():
                if sender['id'] == node_id:
                    continue
                if sender['nfd']['mode'] != 'managed':
                    _fail(field, 'workstation identity routes require managed forwarders')
                if not any(row['from'] == sender['id'] for row in routes):
                    network['routes'].append({'from': sender['id'], 'to': node_id,
                                              'prefix': prefix})

    if not local:
        if benchmark and any(node['nfd']['mode'] != 'managed' for node in nodes.values()):
            _fail('nodes.nfd.mode', 'Repo benchmark requires managed forwarders')
        slurm = platform["slurm"]
        _bind(slurm, "nodes", len(nodes), "platform.slurm.nodes")
        if len({node["host"] for node in nodes.values()}) != len(nodes):
            _fail("nodes", "duplicate allocation node binding")
        for node in nodes.values():
            if node["cpus"] > slurm["tasksPerNode"] * slurm["cpusPerTask"]:
                _fail("node.cpus", "exceeds scheduler CPU reservation per node")
            if len(node["gpu_devices"]) > slurm["gpu"]["count"]:
                _fail("node.gpu_devices", "exceeds scheduler GPU reservation per node")

    writes = _translate_native(config, by_kind, resolve)
    if "actor_log_root" in storage:
        writes.append((storage["actor_log_root"], True, "storage.actor_log_root"))
    protected_roots = [Path(release["prefix"])] + [
        Path(actor["credential_home"]) for actor in actors.values() if not actor["external"]]
    shared_source = None
    for actor in by_kind['provider']:
        params = actor.get('parameters', {})
        if 'experiment-shared-model' not in params:
            continue
        field = 'provider.parameters.experiment-shared-model'
        if (platform['kind'] != 'minindn' or actor['external'] or
                (model_input.get('mode') not in ('source', 'stored') and
                 not ('requester_edge' in config and repo_provisioned)) or
                params.get('selection-provisioned') is not True or
                any(k in params for k in ('cache-compatibility-source-dir', 'artifact-cache-dir'))):
            _fail(field, 'requires local MiniNDN Selection with independent role caches')
        path = resolve(params['experiment-shared-model'], field, exists=True)
        params['experiment-shared-model'] = path
        view = _object(_read_json(Path(path)), field, required={'mode', 'root', 'visible'})
        source_root = Path(resolve(view['root'], field, exists=True, directory=True))
        if (str(source_root) != view['root'] or
                (shared_source is not None and source_root != shared_source) or
                any(source_root == other or source_root in other.parents or
                    other in source_root.parents for other in roots + protected_roots)):
            _fail(field, 'requires one separate absolute source directory')
        if view['mode'] == 'shared_verified':
            resolve(str(source_root / 'source.json'), field, exists=True)
        elif view['mode'] != 'prepare' or view['visible'] != []:
            _fail(field, 'invalid source preparation mode')
        shared_source = source_root
    if shared_source:
        protected_roots.append(shared_source)
    if "controller_recovery_checkpoint" in security:
        checkpoint = Path(security["controller_recovery_checkpoint"])
        parent = checkpoint.parent
        if (any(parent == path or parent in path.parents or path in parent.parents
                for path in protected_roots + roots) or
                any(parent == path or parent in path.parents for path in read_paths)):
            _fail(checkpoint_field, "checkpoint directory overlaps deployment data or credentials")
        if local and (not parent.is_dir() or (checkpoint.exists() and not checkpoint.is_file())):
            _fail(checkpoint_field, "private checkpoint directory must be provisioned")
        protected_roots.append(parent)
    journal = config["requester"].get("conversation", {}).get("journal")
    journal_root = Path(journal["state_root"]) / journal["identity"] if journal else None
    for value, directory, field in writes:
        output = Path(value)
        if any(output == item or (directory and output in item.parents) for item in read_paths):
            _fail(field, "output overlaps protected input")
        if any(output == root or root in output.parents or (directory and output in root.parents)
               for root in protected_roots):
            _fail(field, "output overlaps installed runtime or credentials")
        if journal_root is not None and field != "requester.conversation.journal.state_root" and (
                output == journal_root or journal_root in output.parents or
                (directory and output in journal_root.parents)):
            _fail(field, "output overlaps native conversation journal")
    if local:
        _check_installed_files(release, ledger, by_kind,
                               extra_programs=('bin/fast-ndn-forwarding',) if fast or fast_nodes else ())
    return config


def _translate_native(config, by_kind, resolve):
    benchmark = config.get('operation') == 'repo-benchmark'
    local = config['platform']['kind'] != 'slurm-apptainer'
    network, security = config["network"], config["security"]
    controller = by_kind["controller"][0]["identity"]
    requester_identity = by_kind["requester"][0]["identity"]
    authority_actor = next(iter(by_kind['artifact-authority']), None)
    authority_identity = authority_actor['identity'] if authority_actor else None

    writes = []

    def paths(obj, fields, location, *, exists=True, directory=False, optional=False):
        _object(obj, location)
        for key in fields:
            if key in obj:
                obj[key] = resolve(obj[key], location + "." + key, exists=exists,
                                   directory=directory, optional=optional)
                if not exists and not optional:
                    target = Path(obj[key])
                    if local and not directory and target.exists() and not target.is_file():
                        _fail(location + "." + key, "output must be a regular file path")
                    writes.append((obj[key], directory, location + "." + key))

    def bind(obj, values, location, names=True):
        _object(obj, location)
        for key, value in values.items():
            _bind(obj, key, value, location + "." + key, name=names)

    requester = _object(config["requester"], "requester")
    requester_external = by_kind["requester"][0]["external"]
    authority_external = authority_actor is None or authority_actor['external']
    if requester_external and requester:
        _fail("requester", "external Requester cannot own native process inputs")
    if authority_external and config["artifact_authority"]:
        _fail("artifact_authority", "external Authority cannot own native process inputs")
    split_wan_host = is_split_wan_host(config)
    if not requester_external and not benchmark:
        _translate_requester(requester, network, security, controller, requester_identity,
                             authority_identity, paths, bind,
                             operation=config.get('operation', 'run'),
                             allow_test_barriers=config['platform']['kind'] == 'minindn',
                             allow_wan_trace=split_wan_host or config['platform']['kind'] in
                             ('minindn', 'slurm-apptainer'))
        if 'wan_generation' in requester:
            if not local and requester['model_input']['mode'] != 'source-cache':
                _fail('requester.wan_generation', 'Slurm Wan requires source-cache')
            track_wan_component_paths(requester, paths, shared_source_cache=not local)
        if requester.get('model_input', {}).get('mode') == 'source-cache':
            for provider in by_kind['provider']:
                if provider['external']:
                    if split_wan_host or "uplink" in config["platform"]:
                        continue
                    _fail('requester.model_input', 'source-cache requires managed Providers')
                _bind(provider['parameters'], 'cache-compatibility-source-dir',
                      requester['model_input']['source_directory'],
                      'provider.parameters.cache-compatibility-source-dir')
        if "model_repository" in requester:
            target = requester["model_repository"]
            matches = [a for a in by_kind["repo"] if _name(a["identity"], "actor.identity") ==
                       _name(target["provider_identity"], "requester.model_repository.provider_identity")]
            if len(matches) != 1:
                _fail("requester.model_repository", "requires one declared Repo provider")
            if not matches[0]["external"]:
                expected_node = matches[0]['parameters'].get('repo-node', matches[0]['identity'])
                _bind(target, "repo_node", expected_node,
                      "requester.model_repository.repo_node", name=True)
        if 'repo_target' in requester.get('model_input', {}):
            target = requester['model_input']['repo_target']
            matches = [a for a in by_kind['repo'] if _name(a['identity'], 'actor.identity') ==
                       _name(target['provider_identity'], 'requester.model_input.repo_target.provider_identity')]
            if len(matches) != 1:
                _fail('requester.model_input.repo_target', 'requires one declared Repo provider')
            if not matches[0]['external'] and 'repo-node' in matches[0]['parameters']:
                _bind(target, 'repo_node', matches[0]['parameters']['repo-node'],
                      'requester.model_input.repo_target.repo_node', name=True)
        known_providers = {_name(actor["identity"], "provider.identity") for actor in by_kind["provider"]}
        request = requester["request"]
        if ("require_resource_evidence" in request and
                type(request["require_resource_evidence"]) is not bool):
            _fail("requester.request.require_resource_evidence", "expected boolean")
        if "probe_refresh" in request and (
                config["platform"]["kind"] != "minindn" or
                request["probe_refresh"] not in ("off", "periodic", "short-period", "paired-short")):
            _fail("requester.request.probe_refresh", "invalid MiniNDN refresh policy")
        catalog_config = requester.get("catalog")
        splitter_config = (catalog_config.get("splitter")
                           if isinstance(catalog_config, dict) else None)
        adaptive = False
        profile_present = False
        if isinstance(splitter_config, dict):
            if "adaptive" in splitter_config:
                adaptive = _boolean(splitter_config["adaptive"],
                                    "requester.catalog.splitter.adaptive")
            if "layer_resource_profile" in splitter_config:
                profile_present = True
                _validate_layer_resource_profile(
                    splitter_config["layer_resource_profile"],
                    "requester.catalog.splitter.layer_resource_profile")
        elif isinstance(catalog_config, dict) and "layer_resource_profile" in catalog_config:
            # A catalog-root profile is only meaningful when no splitter object
            # shadows it; the native catalog parses it under splitter.
            profile_present = True
            _validate_layer_resource_profile(
                catalog_config["layer_resource_profile"],
                "requester.catalog.layer_resource_profile")
        if adaptive and not profile_present:
            _fail("requester.catalog.splitter.layer_resource_profile",
                  "adaptive splitter requires a layer resource profile")
        if "expected_turns" in request:
            _integer(request["expected_turns"], "requester.request.expected_turns")
        if "queue_wait_bound_ms_per_item" in request:
            bound = _number(request["queue_wait_bound_ms_per_item"],
                            "requester.request.queue_wait_bound_ms_per_item", 0)
            if not bound > 0:
                _fail("requester.request.queue_wait_bound_ms_per_item",
                      "expected positive number")
        if adaptive:
            # The adaptive strategy materializes at most a bounded Top-B; the
            # V4 snapshot anchors cap at 32, so 16 is the supported ceiling.
            if "max_candidates" not in request:
                _fail("requester.request.max_candidates",
                      "adaptive placement requires a bounded candidate budget")
            candidates = _integer(request["max_candidates"],
                                  "requester.request.max_candidates")
            if not 2 <= candidates <= 16:
                _fail("requester.request.max_candidates",
                      "adaptive placement requires 2..16 candidates")
        mode = request.get("placement_score_mode", "preparation-and-network")
        advisor = request.get("placement_advisor", "off")
        if "sampling" in request:
            field = "requester.request.sampling"
            sampling = request["sampling"]
            wan_sampling = ("wan_generation" in requester and
                            isinstance(splitter_config, dict) and
                            splitter_config.get("kind") == "ONNX_SOURCE" and
                            not requester["wan_generation"].get("single_request", False) and
                            "fixed_placement" not in requester)
            if (not (adaptive or wan_sampling) or advisor != "off" or
                    request.get("placement_strategy") != "native-observation-aware-v4" or
                    request.get("require_resource_evidence") is not True or
                    not isinstance(sampling, dict) or
                    sampling.get("mode") not in ("RANDOM_FEASIBLE", "FIXED_CONTROL") or
                    sampling.get("phase") != "AFTER_ACK" or
                    sampling.get("without_replacement") is not True or
                    sampling.get("use_policy_scores") is not False or
                    sampling.get("frozen_only") is not False or
                    any(key in request or key in sampling for key in ("automatic", "candidates"))):
                _fail(field, "requires independent adaptive V4 collection")
            if sampling["mode"] == "FIXED_CONTROL":
                action = sampling.get("control_action")
                if (sampling.get("split") != "control" or sampling.get("purpose") != "control"
                        or sampling.get("draw") != 0 or sampling.get("prior_attempts", 0) != 0
                        or not isinstance(action, list) or len(action) != 4):
                    _fail(field, "fixed control requires a separate action and an empty history")
            elif ("control_action" in sampling or sampling.get("purpose") == "control" or
                  sampling.get("split") not in ("train", "val")):
                _fail(field, "random collection cannot pin a control")
            for key in ("seed_hex", "order_seed_hex"):
                seed = sampling.get(key)
                if not isinstance(seed, str) or not re.fullmatch(r"[0-9a-f]{16}", seed):
                    _fail(field, "invalid sampling seed")
            history = sampling.get("history")
            if (not isinstance(history, list) or len(history) > 4 or
                    len(history) != _integer(sampling.get("draw"), field, 0) or
                    (history and not sampling.get("pool_digest")) or
                    _integer(sampling.get("check_budget"), field) > 4096):
                _fail(field, "invalid sampling history or budget")
        adaptive_score = mode == ADAPTIVE_SCORE_MODE
        if advisor not in ("off", "shadow", "online") or (
                advisor != "off" and (
                    config["platform"]["kind"] != "minindn" or
                    mode not in ("request-cost", ADAPTIVE_SCORE_MODE,
                                 "preparation-and-network") or
                    request.get("placement_strategy") != "native-observation-aware-v4" or
                    request.get("independent_requests") is not True or
                    type(request.get("max_candidates")) is not int or request["max_candidates"] < 2 or
                    any(row["resources"]["gpu_devices"] for row in by_kind["provider"]))):
            _fail("requester.request.placement_advisor", "requires independent CPU placement")
        learned = mode in ("learned-cost", "linear-rank")
        if ((not learned and mode not in ("preparation-and-network", "network-only",
                                           "request-cost", ADAPTIVE_SCORE_MODE)) or
                (mode != "preparation-and-network" and
                 request.get("placement_strategy") != "native-observation-aware-v4")):
            _fail("requester.request.placement_score_mode", "invalid V4 placement objective")
        if adaptive or adaptive_score:
            # The adaptive splitter and request-cost-v2 bound the joint policy
            # search; the native runtime requires an explicit budget and a
            # legacy 60s default would defeat the bounded search.
            if "max_policy_ms" not in request:
                _fail("requester.request.max_policy_ms",
                      "requires an explicit adaptive policy bound")
            if _integer(request["max_policy_ms"],
                        "requester.request.max_policy_ms") > 2000:
                _fail("requester.request.max_policy_ms",
                      "exceeds native policy limit 2000 ms")
        elif "max_policy_ms" in request:
            if _integer(request["max_policy_ms"],
                        "requester.request.max_policy_ms") > 60000:
                _fail("requester.request.max_policy_ms",
                      "exceeds native policy limit 60000 ms")
        if mode in ("request-cost", ADAPTIVE_SCORE_MODE) or learned or (
                mode == "preparation-and-network" and advisor != "off"):
            field = "requester.request.placement_calibration"
            if (config["platform"]["kind"] != "minindn" or
                    request.get("require_resource_evidence") is not True):
                _fail(field, "requires MiniNDN with strict resource evidence")
            source = _object(request.get("placement_calibration"), field,
                             {"path", "sha256"}, {"path", "sha256"})
            source["path"] = resolve(source["path"], field + ".path", exists=True)
            path = Path(source["path"])
            if (not 0 < path.stat().st_size <= 1024 * 1024 or
                    "sha256:" + _digest_file(path) != source["sha256"]):
                _fail(field, "invalid calibration size or digest")
            _validate_calibration_content(path, field)
        elif "placement_calibration" in request:
            _fail("requester.request.placement_calibration", "unused calibration")
        if learned:
            field = "requester.request.placement_weights"
            keys = {"path", "sha256", "shadow"}
            weights = _object(request.get("placement_weights"), field, keys, keys)
            _boolean(weights["shadow"], field + ".shadow")
            weights["path"] = resolve(weights["path"], field + ".path", exists=True)
            path = Path(weights["path"])
            if (not 0 < path.stat().st_size <= 65536 or
                    "sha256:" + _digest_file(path) != weights["sha256"]):
                _fail(field, "invalid model size or digest")
        elif "placement_weights" in request:
            _fail("requester.request.placement_weights", "unused weights")
        if "placement_strategy" in request:
            field = "requester.request.placement_strategy"
            strategy = _string(request["placement_strategy"], field)
            if "fixed_placement" in requester:
                _fail(field, "cannot be combined with fixed_placement")
            if strategy == "native-observation-aware-v4":
                for provider in by_kind["provider"]:
                    if "roles" in provider.get("parameters", {}):
                        _fail("provider.parameters.roles", "dynamic placement requires role-free startup")
        if "provider_names" in request:
            references = [_name(value, "requester.request.provider_names") for value in
                          _array(request["provider_names"], "requester.request.provider_names")]
            if len(set(references)) != len(references) or not set(references) <= known_providers:
                _fail("requester.request.provider_names", "duplicate or undeclared Provider reference")
        if "preferred_providers_by_role" in request:
            field = "requester.request.preferred_providers_by_role"
            preferences = _object(request["preferred_providers_by_role"], field)
            if ("fixed_placement" in requester or len(preferences) > 128 or
                    any(not role or len(role) > 256 or _name(value, field) not in known_providers
                        for role, value in preferences.items())):
                _fail(field, "requires dynamic placement with declared Providers")
        if "fixed_placement" in requester:
            placement = _object(requester["fixed_placement"], "requester.fixed_placement")
            references = _object(placement.get("role_providers"), "requester.fixed_placement.role_providers")
            if any(_name(value, "requester.fixed_placement.role_providers") not in known_providers
                   for value in references.values()):
                _fail("requester.fixed_placement.role_providers", "undeclared Provider reference")
    authority_config = _object(config["artifact_authority"], "artifact_authority")
    if not authority_external:
        _translate_authority(authority_config, network, security, controller, requester_identity,
                             authority_identity, paths, bind)
    if not requester_external and not authority_external and 'grant' in requester and (
            requester["grant"]["protection_epoch"] != authority_config["authority"]["protection_epoch"]):
        _fail("authority.protection_epoch", "conflicts with requester grant epoch")

    for actor in config["actors"]:
        if actor["external"]:
            continue
        parameters = actor["parameters"]
        periodic = "core-svs-periodic-sync-ms"
        if periodic in parameters:
            field = "actor.parameters." + periodic
            if actor["kind"] not in ("requester", "repo", "provider", "artifact-authority"):
                _fail(field, "requires a native User or Provider actor")
            if _integer(parameters[periodic], field) > 3600000:
                _fail(field, "exceeds native periodic-sync limit 3600000 ms")
        if actor["kind"] == "provider":
            _object(parameters, "provider.parameters", {
                "roles", "selection-provisioned", "selection-offer-key-file",
                "offer-backend", "offer-can-provision",
                "offer-has-model", "permission-wait-ms", "workers", "handler-threads", "ack-threads",
                "artifact-cache-dir", "artifact-cache-entries", "artifact-cache-max-mib",
                "runner-cache-entries",
                "load-estimate-ms-per-mib", "assembly-estimate-ms-per-mib",
                "acquisition-session-establish-ms", "queue-wait-bound-ms-per-item",
                "exact-packet-disk-mib",
                "tensor-segment-bytes",
                "statistics-file",
                "cache-compatibility-source-dir", "experiment-shared-model",
                "compute-benchmark", "compute-benchmark-digest", "compute-benchmark-store",
                "gguf-chat-runtime-config", "gguf-strata-cache-root",
                "allow-selection-generation-options", "sample-kv-state-values",
                "capture-ort-profiles",
                "declared-cpu-ops", "cuda-arena-strategy", "cuda-gpu-mem-limit-mb",
                "limit-cpu-millicores", "limit-memory-mib", "limit-device-memory-mib", "limit-disk-mib",
                "limit-nic-mbps", "nic-interface", "disk-media",
                "cuda-compact-cublas-workspace",
                "compile-tp-onnx", "onnx-cpu-threads", "tensor-on-demand", "tensor-auth",
                "enable-segment-manifest",
                "capture-complete-kv-state", "capture-logits-output",
                "capture-gguf-blocks", "capture-max-request-bytes",
                "enable-admission-lease", "require-execution-lease", "execution-policy", "admission-lease-ttl-ms",
                "grant-authority-public-key", "recipient-key-map", "repo-fetch-timeout-ms",
                "assembly-timeout-ms", "core-work-timeout-ms", "core-svs-periodic-sync-ms",
                "conversation-retention-ms", "kv-handoff-config",
                "wan-denoise-loop", "experiment-repo-probe"})
            if "experiment-repo-probe" in parameters and (
                    config["platform"]["kind"] != "minindn" or len(by_kind["repo"]) != 1 or
                    parameters["experiment-repo-probe"] not in ("request-only", "startup", "periodic")):
                _fail("provider.parameters.experiment-repo-probe",
                      "expected request-only, startup or periodic on MiniNDN with one Repo")
            if "wan-denoise-loop" in parameters:
                # The DiT Provider owns the whole denoise schedule, so its
                # bounded loop is part of the sealed configuration rather than
                # an operator environment variable.
                loop_field = "provider.parameters.wan-denoise-loop"
                loop = _string(parameters["wan-denoise-loop"], loop_field)
                try:
                    import json as _json
                    decoded = _json.loads(loop)
                except ValueError:
                    _fail(loop_field, "expected a JSON object")
                if not isinstance(decoded, dict) or set(decoded) - {"steps", "guidance", "shift",
                                                                   "latent_slot", "output_slot",
                                                                   "context_slot", "timestep_slot",
                                                                   "positive_context_slot",
                                                                   "negative_context_slot",
                                                                   "video_valid_slot"}:
                    _fail(loop_field, "unsupported denoise loop fields")
                steps = decoded.get("steps")
                if type(steps) is not int or not 1 <= steps <= 4096:
                    _fail(loop_field, "steps must be within 1..4096")
                for key in ("guidance", "shift"):
                    value = decoded.get(key)
                    if value is not None and (type(value) not in (int, float) or not value > 0):
                        _fail(loop_field, key + " must be positive")
            if "core-work-timeout-ms" in parameters:
                field = "provider.parameters.core-work-timeout-ms"
                work_timeout = _integer(parameters["core-work-timeout-ms"], field, minimum=100)
                if work_timeout > 600000:
                    _fail(field, "exceeds Core work limit 600000 ms")
                if requester_external:
                    _fail(field, "requires a managed Requester with an explicit request budget")
                if "timeout_ms" not in requester["request"]:
                    _fail(field, "requires explicit requester.request.timeout_ms")
                request_timeout = _integer(requester["request"]["timeout_ms"],
                                           "requester.request.timeout_ms")
                if work_timeout > request_timeout:
                    _fail(field, "exceeds requester.request.timeout_ms")
            grant_fields = {"grant-authority-public-key", "recipient-key-map"}
            if parameters.keys() & grant_fields and not grant_fields <= parameters.keys():
                _fail("provider.parameters", "grant public hint and recipient key map are required together")
            paths(parameters, tuple(sorted(grant_fields)), "provider.parameters")
            if grant_fields <= parameters.keys() and local:
                hint = Path(parameters["grant-authority-public-key"])
                resolve(str(hint.parent / "trust-root-registry-v1.json"),
                        "provider.grant.registry", exists=True)
                selected = provider_recipient_map(parameters["recipient-key-map"], actor["identity"])
                resolve(selected[actor["identity"]], "provider.recipient-private-key", exists=True)
            for key in ("selection-provisioned", "offer-can-provision", "offer-has-model",
                        "allow-selection-generation-options",
                        "enable-segment-manifest", "capture-ort-profiles", "compile-tp-onnx", "tensor-on-demand",
                        "enable-admission-lease", "require-execution-lease", "sample-kv-state-values",
                        "capture-complete-kv-state", "capture-gguf-blocks"):
                if key in parameters:
                    _boolean(parameters[key], "provider.parameters." + key)
            if parameters.get("selection-provisioned"):
                if not parameters.get("selection-offer-key-file") or not grant_fields <= parameters.keys():
                    _fail("provider.parameters.selection-provisioned",
                          "requires signed offer and grant credentials")
                if ("roles" in parameters or "kv-handoff-config" in parameters
                        or parameters.get("offer-has-model")
                        or parameters.get("enable-admission-lease")
                        or parameters.get("execution-policy") == "LEGACY_READY_SET_V1"):
                    _fail("provider.parameters.selection-provisioned",
                          "requires role-free startup with data-driven execution")
            compute_keys = {"compute-benchmark", "compute-benchmark-digest", "compute-benchmark-store"}
            if compute_keys.intersection(parameters):
                field = "provider.parameters.compute-benchmark"
                gpu = actor["resources"]["gpu_devices"]
                backend = parameters.get("offer-backend", "onnxruntime-cpu")
                device_counts = {"onnxruntime-cpu": 0, "onnxruntime-cuda": 1,
                                 "gguf-llama-folder-cpu": 0, "gguf-llama-folder-cuda": 1,
                                 "gguf-strata-folder-cuda": 1}
                if (not compute_keys <= parameters.keys() or not parameters.get("selection-provisioned")
                        or not isinstance(backend, str) or device_counts.get(backend) != len(gpu)):
                    _fail(field, "requires a suite, digest and store for a matching role-free device")
                expected = _string(parameters["compute-benchmark-digest"], field)
                if not DIGEST.fullmatch(expected):
                    _fail(field, "invalid benchmark digest")
                paths(parameters, ("compute-benchmark", "compute-benchmark-store"),
                      "provider.parameters", directory=True)
                root = Path(parameters["compute-benchmark"])
                store = Path(parameters["compute-benchmark-store"])
                if root == store or root in store.parents or store in root.parents:
                    _fail(field, "store must be separate from the suite")
                if local:
                    source_file = Path(resolve(str(root / "suite.json"), field, exists=True))
                    if (source_file.stat().st_size > 8192 or
                            "sha256:" + _digest_file(source_file) != expected):
                        _fail(field, "benchmark suite digest mismatch")
                    if store.stat().st_mode & 0o077 or not os.access(store, os.W_OK):
                        _fail(field, "benchmark store must be private and writable")
            if "tensor-auth" in parameters:
                auth = parameters["tensor-auth"]
                if auth not in ("hmac-salt", "rsa", "ecdsa", "rsa-manifest", "ecdsa-manifest"):
                    _fail("provider.parameters.tensor-auth", "unknown tensor authentication mode")
                manifest = parameters.get("enable-segment-manifest")
                if auth != "hmac-salt" and manifest is not None and manifest != auth.endswith("-manifest"):
                    _fail("provider.parameters.tensor-auth", "conflicts with enable-segment-manifest")
            if "declared-cpu-ops" in parameters:
                value = parameters["declared-cpu-ops"]
                if (not isinstance(value, str) or len(value) > 512 or
                        not re.fullmatch(r"[A-Za-z0-9_]+(,[A-Za-z0-9_]+)*", value)):
                    _fail("provider.parameters.declared-cpu-ops",
                          "expected comma-separated operator names")
            if "cuda-arena-strategy" in parameters and parameters["cuda-arena-strategy"] not in (
                    "kSameAsRequested", "kNextPowerOfTwo"):
                _fail("provider.parameters.cuda-arena-strategy",
                      "expected kSameAsRequested or kNextPowerOfTwo")
            if "cuda-gpu-mem-limit-mb" in parameters:
                _integer(parameters["cuda-gpu-mem-limit-mb"],
                         "provider.parameters.cuda-gpu-mem-limit-mb", minimum=1)
                if parameters["cuda-gpu-mem-limit-mb"] > 65536:
                    _fail("provider.parameters.cuda-gpu-mem-limit-mb", "exceeds 65536 MiB")
            if "limit-device-memory-mib" in parameters:
                field = "provider.parameters.limit-device-memory-mib"
                if _integer(parameters["limit-device-memory-mib"], field) > 2_147_483_647:
                    _fail(field, "exceeds the native integer range")
            if "mps_active_thread_percentage" in actor["resources"]:
                cap = parameters.get("limit-device-memory-mib")
                if cap is None or parameters.get("offer-backend") != "onnxruntime-cuda":
                    _fail("provider.parameters", "MPS requires native CUDA and a device memory cap")
                if parameters.get("cuda-gpu-mem-limit-mb", cap) > cap:
                    _fail("provider.parameters.cuda-gpu-mem-limit-mb", "exceeds the MPS client cap")
            field = "provider.parameters.cuda-compact-cublas-workspace"
            if (_boolean(parameters.get("cuda-compact-cublas-workspace", False), field) and
                    not actor["resources"]["gpu_devices"]):
                _fail(field, "requires a GPU device")
            if "wan_generation" in requester:
                if (parameters.get("enable-segment-manifest") is False
                        or parameters.get("tensor-auth") in ("rsa", "ecdsa")):
                    _fail("provider.parameters.enable-segment-manifest",
                          "Wan generation requires signed segment manifests")
                # Freeze the effective setting in the managed launch rather than
                # relying on the packaged Provider's compiled default.
                parameters["enable-segment-manifest"] = True
            if parameters.get("capture-gguf-blocks"):
                field = "provider.parameters.capture-gguf-blocks"
                if not parameters.get("capture-complete-kv-state"):
                    _fail(field, "requires capture-complete-kv-state")
                if "capture-logits-output" not in parameters:
                    _fail(field, "requires capture-logits-output")
            if parameters.get("sample-kv-state-values") and parameters.get("capture-complete-kv-state"):
                _fail("provider.parameters", "choose one KV qualification mode")
            if "capture-logits-output" in parameters:
                field = "provider.parameters.capture-logits-output"
                name = _string(parameters["capture-logits-output"], field)
                names = name.split(",")
                sampled = parameters.get("sample-kv-state-values") and name == "logits"
                if (not (parameters.get("capture-complete-kv-state") or sampled) or
                        len(name.encode()) > 4096 or len(names) > 64 or
                        any(not value or len(value.encode()) > 1024 for value in names) or
                        len(set(names)) != len(names)):
                    _fail(field, "requires compatible KV mode and unique output names of at most "
                                 "1024 bytes each")
            if "capture-max-request-bytes" in parameters:
                field = "provider.parameters.capture-max-request-bytes"
                if not parameters.get("capture-complete-kv-state"):
                    _fail(field, "requires complete KV mode")
                if _integer(parameters["capture-max-request-bytes"], field) > 4 * 1024 * 1024 * 1024:
                    _fail(field, "exceeds qualification capture ceiling")
            if "ack-threads" in parameters:
                _integer(parameters["ack-threads"], "provider.parameters.ack-threads", minimum=0)
            for key, maximum in (
                    ("limit-cpu-millicores", min(4_096_000, actor["resources"]["cpus"] * 1000)),
                    ("limit-memory-mib", 2_147_483_647),
                    ("limit-disk-mib", 2_147_483_647),
                    ("limit-nic-mbps", 2_147_483_647)):
                if key in parameters:
                    field = "provider.parameters." + key
                    if _integer(parameters[key], field) > maximum:
                        _fail(field, f"exceeds limit {maximum}")
            if "onnx-cpu-threads" in parameters:
                field = "provider.parameters.onnx-cpu-threads"
                threads = _integer(parameters["onnx-cpu-threads"], field)
                if threads > 1 and parameters.get("offer-backend", "onnxruntime-cpu") not in (
                        "onnxruntime", "onnxruntime-cpu"):
                    _fail(field, "requires an ONNX CPU backend")
                budget = parameters.get("limit-cpu-millicores", actor["resources"]["cpus"] * 1000)
                if threads > min(4096, budget // 1000):
                    _fail(field, "exceeds Provider CPU budget")
                if threads > 1 and not parameters.get("selection-provisioned"):
                    _fail(field, "requires selection-provisioned execution leases")
            if "nic-interface" in parameters:
                field = "provider.parameters.nic-interface"
                name = _string(parameters["nic-interface"], field)
                if name in (".", "..") or not re.fullmatch(r"[A-Za-z0-9_.-]{1,15}", name):
                    _fail(field, "invalid interface name")
                if "limit-nic-mbps" not in parameters:
                    _fail(field, "requires limit-nic-mbps")
            if "disk-media" in parameters:
                field = "provider.parameters.disk-media"
                if _string(parameters["disk-media"], field) not in {
                        "ssd", "nvme", "hdd", "network", "memory"}:
                    _fail(field, "unsupported native storage media")
                if "limit-disk-mib" not in parameters:
                    _fail(field, "requires limit-disk-mib")
            for key in ("permission-wait-ms", "workers", "handler-threads",
                        "admission-lease-ttl-ms", "repo-fetch-timeout-ms", "conversation-retention-ms",
                        "assembly-timeout-ms", "artifact-cache-entries", "artifact-cache-max-mib",
                        "exact-packet-disk-mib", "tensor-segment-bytes"):
                if key in parameters:
                    _integer(parameters[key], "provider.parameters." + key)
            if "runner-cache-entries" in parameters:
                _integer(parameters["runner-cache-entries"],
                         "provider.parameters.runner-cache-entries", minimum=0)
            if "load-estimate-ms-per-mib" in parameters:
                _integer(parameters["load-estimate-ms-per-mib"],
                         "provider.parameters.load-estimate-ms-per-mib", minimum=0)
            if "assembly-estimate-ms-per-mib" in parameters:
                _integer(parameters["assembly-estimate-ms-per-mib"],
                         "provider.parameters.assembly-estimate-ms-per-mib", minimum=0)
            if "acquisition-session-establish-ms" in parameters:
                _integer(parameters["acquisition-session-establish-ms"],
                         "provider.parameters.acquisition-session-establish-ms", minimum=0)
            if "queue-wait-bound-ms-per-item" in parameters:
                _integer(parameters["queue-wait-bound-ms-per-item"],
                         "provider.parameters.queue-wait-bound-ms-per-item", minimum=0)
            if parameters.get("repo-fetch-timeout-ms", 1) > 2147483647:
                _fail("provider.parameters.repo-fetch-timeout-ms", "exceeds native signed int timeout")
            if parameters.get("artifact-cache-max-mib", 1) > 2147483647:
                _fail("provider.parameters.artifact-cache-max-mib", "exceeds native signed int MiB limit")
            for key in ("artifact-cache-entries", "runner-cache-entries"):
                if parameters.get(key, 1) > 2147483647:
                    _fail("provider.parameters." + key, "exceeds native signed int entry limit")
            if parameters.get("exact-packet-disk-mib", 1) > 131072:
                _fail("provider.parameters.exact-packet-disk-mib", "exceeds native disk ceiling")
            if parameters.get("tensor-segment-bytes", 1) > 8800:
                _fail("provider.parameters.tensor-segment-bytes", "exceeds native NDN packet ceiling")
            if parameters.get("conversation-retention-ms", 1) > 3600000:
                _fail("provider.parameters.conversation-retention-ms", "exceeds native retention limit")
            if parameters.get("assembly-timeout-ms", 1) > _native_assembly_limit_ms():
                _fail("provider.parameters.assembly-timeout-ms", "exceeds native assembly limit")
            for key in ("roles", "offer-backend", "execution-policy"):
                if key in parameters:
                    _string(parameters[key], "provider.parameters." + key)
            if "execution-policy" in parameters and parameters["execution-policy"] not in {
                    "DATA_DRIVEN_V2", "LEGACY_READY_SET_V1"}:
                _fail("provider.parameters.execution-policy", "unsupported native execution policy")
            if parameters.get("execution-policy") == "LEGACY_READY_SET_V1" and not parameters.get("require-execution-lease"):
                _fail("provider.parameters.execution-policy", "legacy policy requires execution lease")
            paths(parameters, ("selection-offer-key-file", "kv-handoff-config"), "provider.parameters")
            strata = (parameters.get('selection-provisioned') is True and
                      parameters.get('offer-backend') == 'gguf-strata-folder-cuda')
            if strata != ('gguf-strata-cache-root' in parameters) or (strata and
                    len(actor['resources']['gpu_devices']) != 1):
                _fail('provider.parameters.gguf-strata-cache-root',
                      'requires a selection-provisioned Strata Provider with one GPU')
            paths(parameters, ('gguf-strata-cache-root',), 'provider.parameters', directory=True)
            paths(parameters, ('gguf-chat-runtime-config',), 'provider.parameters')
            chat_runtime = 'gguf-chat-runtime-config' in parameters
            if (parameters.get('offer-backend') == 'llama-server-cpu') != chat_runtime or (
                    chat_runtime and parameters.get('selection-provisioned') is not True):
                _fail('provider.parameters.gguf-chat-runtime-config',
                      'requires selection-provisioned llama-server-cpu offers')
            paths(parameters, ("artifact-cache-dir",), "provider.parameters", exists=False, directory=True)
            paths(parameters, ('cache-compatibility-source-dir',), 'provider.parameters',
                  optional=True, directory=True)
            if ('service_window_seconds' in config and
                    any(key in config['platform'] for key in ('source_cache_payloads', 'source_cache_objects')) and
                    not parameters.get('cache-compatibility-source-dir')):
                _fail('provider.parameters.cache-compatibility-source-dir',
                      'requires an explicit Provider cache root for source-cache overlays')
            paths(parameters, ("statistics-file",), "provider.parameters", exists=False)
        elif actor['kind'] == 'repo':
            _object(parameters, 'repo.parameters', {'request-timeout-ms', 'repo-node',
                                                 'cache-bytes', 'large-object-threshold-bytes',
                                                 'core-svs-periodic-sync-ms', 'handler-threads',
                                                 *REPO_MANIFEST_SERVER_OPTIONS})
            if not local and not benchmark and (
                    parameters.keys() & {'handler-threads', *REPO_MANIFEST_SERVER_OPTIONS}):
                _fail('repo.parameters', 'manifest tuning requires local or Repo benchmark deployment')
            for option, limit in REPO_MANIFEST_SERVER_OPTIONS.items():
                if option not in parameters:
                    continue
                field = 'repo.parameters.' + option
                if isinstance(limit, int):
                    if _integer(parameters[option], field, 0) > limit:
                        _fail(field, 'exceeds the native packet-set limit')
                elif parameters[option] not in limit:
                    _fail(field, 'unsupported native option')
            if 'handler-threads' in parameters:
                field = 'repo.parameters.handler-threads'
                if _integer(parameters['handler-threads'], field) > actor['resources']['cpus']:
                    _fail(field, 'exceeds the declared Repo CPU budget')
            for option in ('cache-bytes', 'large-object-threshold-bytes'):
                if option in parameters:
                    value = _integer(parameters[option], 'repo.parameters.' + option, 1)
                    if value > 18446744073709551615:
                        _fail('repo.parameters.' + option, 'exceeds native unsigned 64-bit range')
            if 'repo-node' in parameters:
                _name(parameters['repo-node'], 'repo.parameters.repo-node')
            if 'request-timeout-ms' in parameters:
                timeout = _integer(parameters['request-timeout-ms'],
                                   'repo.parameters.request-timeout-ms', 251)
                if timeout > 2147483647:
                    _fail('repo.parameters.request-timeout-ms', 'exceeds native signed int')
        elif parameters.keys() - {periodic, *ROLLOVER_PARAMETERS}:
            _fail("actor.parameters", "role parameters belong in common/native configuration")
        elif actor['kind'] == 'controller':
            paths(parameters, ('signer-handoff-file',), "controller.parameters")
    barrier_outputs = {requester[key][field]
                       for key in ('test_stream_barrier', 'test_handoff_barrier', 'test_network_barrier') if key in requester
                       for field in ('ready_file', 'release_file')}
    barrier_locations = {'requester.' + key + '.' + field
                         for key in ('test_stream_barrier', 'test_handoff_barrier', 'test_network_barrier')
                         for field in ('ready_file', 'release_file')}
    for path, _, location in writes:
        if path in barrier_outputs and location not in barrier_locations:
            _fail(location, 'barrier path overlaps another output')
    if 'wan_generation' in requester and not requester_external and not benchmark:
        output = Path(requester['wan_generation']['output_directory'])
        for path, _, location in writes:
            if location == 'requester.wan_generation.output_directory':
                continue
            target = Path(path)
            if target == output or output in target.parents:
                _fail(location, 'overlaps Wan clip output directory')
    return writes


def wan_component_files(requester):
    """Read the two native model records with paths relative to each file."""
    for component in ('denoiser', 'decoder'):
        path = Path(requester['wan_generation'][component + '_config_file'])
        location = 'requester.wan_generation.' + component
        yield path, _object(_read_json(path), location), location


def track_wan_component_paths(requester, paths, *, shared_source_cache=False):
    local_cache = requester['model_input']['mode'] == 'source-cache'
    seen_private = {requester['model_input'][key] for key in
                    ('private_handle_file', 'preparation_state_file')
                    if key in requester['model_input']}
    for path, config, location in wan_component_files(requester):
        if config.get('schema') != 'ndnsf-di-native-requester-v1' or (
                config.keys() & {'wan_generation', 'turns', 'conversation', 'kv_handoff'}):
            _fail(location, 'expected one native Wan component configuration')

        def component_paths(obj, fields, field, **options):
            copies = {key: str(path.parent / _string(obj[key], field + '.' + key))
                      for key in fields if key in obj}
            if shared_source_cache:
                for key, value in copies.items():
                    normalized = os.path.normpath(value)
                    if str(Path(value).resolve()) != normalized:
                        _fail(field + '.' + key, 'shared Wan component input must not use symlinks')
                    copies[key] = normalized
            paths(copies, fields, field, **options)
            return copies

        model = _object(config.get('model_input'), location + '.model_input', required={'mode'})
        mode = model['mode']
        if mode not in ('source', 'stored'):
            _fail(location + '.model_input.mode', 'expected source or stored')
        if local_cache:
            if model != {'mode': 'source'}:
                _fail(location + '.model_input', 'local Wan cache requires a source-only component')
        else:
            target = requester['model_input']['repo_target']
            if model.get('repo_target', target) != target:
                _fail(location + '.model_input.repo_target', 'must match the Requester Repo target')
            model_keys = ['private_handle_file']
            if mode == 'source':
                model_keys.append('preparation_state_file')
            _object(model, location + '.model_input', required=set(model_keys))
            private = component_paths(model, model_keys, location + '.model_input',
                                      exists=mode == 'stored')
            if (len(set(private.values())) != len(private) or
                    seen_private.intersection(private.values())):
                _fail(location + '.model_input', 'component private files must be distinct')
            seen_private.update(private.values())
        source = _object(_object(config.get('catalog'), location + '.catalog').get('source'),
                         location + '.catalog.source')
        if mode == 'source' and not local_cache:
            component_paths(source, ('file', 'initializer_file'), location + '.catalog.source')
        elif source.keys() & {'file', 'initializer_file'}:
            _fail(location + '.catalog.source', 'use only the configured model store')
        for key, fields in (
                ('core', ('trust_schema_file',)),
                ('grant', ('requester_private_key_file', 'authority_public_key_file'))):
            resolved = component_paths(_object(config.get(key), location + '.' + key), fields,
                                       location + '.' + key)
            if shared_source_cache and key == 'grant':
                requester_key = requester['grant']['requester_private_key_file']
                if resolved.get('requester_private_key_file') != requester_key:
                    _fail(location + '.grant', 'must use the managed Requester private key')
        admission = _object(config.get('offer_admission', {}), location + '.offer_admission')
        keys = _object(admission.get('public_key_files', {}), location + '.offer_admission.keys')
        component_paths(keys, tuple(keys), location + '.offer_admission.public_key_files')


def _translate_requester(requester, network, security, controller, requester_identity,
                         authority_identity, paths, bind, *, operation='run',
                         allow_test_barriers=False, allow_wan_trace=False):
    model_input = _object(requester.get('model_input', {'mode': 'source'}), 'requester.model_input')
    mode = model_input.get('mode')
    local_gguf_folder = uses_gguf_folder(requester)
    local_gguf = local_gguf_folder or uses_local_gguf(requester)
    gguf_repository = False
    if local_gguf_folder and mode in ('publish-stored', 'stored'):
        model = _object(requester['catalog'].get('model'), 'requester.catalog.model')
        adapter = _object(model.get('adapter'), 'requester.catalog.model.adapter')
        gguf_repository = adapter.get('name') == 'gguf-llama-chat'
    if mode not in ('source', 'publish-stored', 'stored', 'source-cache'):
        _fail('requester.model_input.mode', 'expected source, publish-stored, stored or source-cache')
    limits = _object(requester.get('limits', {}), 'requester.limits')
    if 'large_data_ims_limit' in limits:
        field = 'requester.limits.large_data_ims_limit'
        if _integer(limits['large_data_ims_limit'], field) > 1000000:
            _fail(field, 'exceeds 1000000 packets')
    if 'publication_ms' in limits:
        field = 'requester.limits.publication_ms'
        if _integer(limits['publication_ms'], field) > 86400000:
            _fail(field, 'exceeds 24 hours')
    wan = requester.get('wan_generation')
    if 'wan_generation' in requester:
        if operation != 'run' or mode not in ('source', 'stored', 'source-cache') or (
                requester.keys() & {'turns', 'conversation', 'kv_handoff'}):
            _fail('requester.wan_generation', 'requires a Wan model source without turns')
        field = 'requester.wan_generation'
        models = ('denoiser_config_file', 'decoder_config_file')
        _object(wan, field, required={*models, 'output_directory'})
        paths(wan, models, field)
        if wan[models[0]] == wan[models[1]]:
            _fail(field, 'expected distinct DiT and VAE configuration files')
        paths(wan, ('output_directory',), field, exists=False, directory=True)
        if 'tokenizer' in wan:
            tokenizer = _object(wan['tokenizer'], field + '.tokenizer', required={'file'})
            paths(tokenizer, ('file',), field + '.tokenizer')
    if 'test_wan_fixture_trace' in requester:
        enabled = _boolean(requester['test_wan_fixture_trace'], 'requester.test_wan_fixture_trace')
        if enabled and (not allow_wan_trace or requester.get('test_only') is not True or not wan):
            _fail('requester.test_wan_fixture_trace',
                  'requires Wan generation on MiniNDN or Slurm and test_only=true, '
                  'or a split Wan workstation with test_only=true')
    if 'test_wan_fixture_trace_max_bytes' in requester:
        field = 'requester.test_wan_fixture_trace_max_bytes'
        if requester.get('test_wan_fixture_trace') is not True:
            _fail(field, 'requires test_wan_fixture_trace=true')
        if _integer(requester['test_wan_fixture_trace_max_bytes'], field) > 2 << 30:
            _fail(field, 'exceeds native trace byte limit')
    barrier_paths = set()
    for key in ('test_stream_barrier', 'test_handoff_barrier', 'test_network_barrier'):
        if key not in requester:
            continue
        location = 'requester.' + key
        if not allow_test_barriers or requester.get('test_only') is not True:
            _fail(location, 'experiment harness field requires explicit MiniNDN test_only=true')
        barrier = _object(requester[key], location,
                          {'ready_file', 'release_file', 'timeout_ms'},
                          {'ready_file', 'release_file', 'timeout_ms'})
        handoff = _object(requester.get('kv_handoff', {}), 'requester.kv_handoff')
        maximum = (650000 if key == 'test_handoff_barrier' and
                   handoff.get('wait_for_departure') is True else 60000)
        if _integer(barrier['timeout_ms'], location + '.timeout_ms') > maximum:
            _fail(location + '.timeout_ms', 'exceeds native barrier limit')
        paths(barrier, ('ready_file', 'release_file'), location, exists=False)
        for field in ('ready_file', 'release_file'):
            path = barrier[field]
            if path in barrier_paths:
                _fail(location + '.' + field, 'barrier output paths must be distinct')
            barrier_paths.add(path)
    _bind(requester, "schema", "ndnsf-di-native-requester-v1", "requester.schema")
    fields = {'mode', 'repo_target', 'private_handle_file'}
    if local_gguf and not gguf_repository:
        location = 'requester.model_input'
        _object(model_input, location, {'mode'}, {'mode'})
        if mode != 'source' or requester.keys() & {
                'wan_generation', 'model_repository', 'repository',
                'encrypted_repository', 'cache_compatibility'}:
            _fail(location, 'local GGUF requires source mode without model Repo or legacy cache')
        # Native local GGUF defaults to source. Do not render the legacy source
        # publication block or create its private model handles.
        requester.pop('model_input', None)
        catalog = requester['catalog']
        if 'publication' in catalog:
            _fail('requester.catalog.publication', 'local GGUF uses pinned staged material')
        location = 'requester.catalog.source'
        required = ({'gguf_folder'} if local_gguf_folder else
                    {*GGUF_REQUESTER_INDEX_PATHS, GGUF_REQUESTER_METADATA_DIRECTORY})
        source = _object(catalog.get('source'), location, required=required)
        if source.keys() & {'file', 'initializer_file'}:
            _fail(location, 'local GGUF uses a material index and metadata shard')
        if local_gguf_folder:
            paths(source, ('gguf_folder',), location, directory=True)
        else:
            paths(source, GGUF_REQUESTER_INDEX_PATHS, location)
            paths(source, (GGUF_REQUESTER_METADATA_DIRECTORY,), location, directory=True)
    elif mode == 'source-cache':
        fields = {'mode', 'source_directory', 'source_namespace'}
        if operation != 'run':
            _fail('requester.model_input', 'source-cache is inference only')
        if requester.keys() & {'model_repository', 'encrypted_repository', 'cache_compatibility'}:
            _fail('requester.model_input', 'source-cache cannot combine publication modes')
    cache_prepare = operation == 'cache-prepare'
    if cache_prepare:
        if mode != 'source':
            _fail('requester.model_input.mode', 'cache-prepare requires source mode')
        if requester.keys() & {'model_repository', 'encrypted_repository'}:
            _fail('requester', 'cache-prepare cannot publish to a model Repo')
        cache = _object(requester.get('cache_compatibility'), 'requester.cache_compatibility',
                        {'enabled', 'source_namespace', 'source_directory', 'publish_only'},
                        {'enabled', 'source_namespace', 'source_directory'})
        if cache['enabled'] is not True:
            _fail('requester.cache_compatibility.enabled', 'cache-prepare requires enabled=true')
        if cache.get('publish_only') is not True:
            _fail('requester.cache_compatibility.publish_only', 'cache-prepare requires publish_only=true')
        if not DIGEST.fullmatch(_string(cache['source_namespace'],
                                       'requester.cache_compatibility.source_namespace')):
            _fail('requester.cache_compatibility.source_namespace', 'expected sha256 digest')
        _string(cache['source_directory'], 'requester.cache_compatibility.source_directory')
    if mode in ('source', 'publish-stored'):
        fields.add('preparation_state_file')
        if mode == 'publish-stored' and operation != 'prepare':
            _fail('requester.model_input.mode', 'publish-stored requires prepare operation')
    if mode == 'stored' and operation == 'prepare':
        _fail('requester.model_input.mode', 'stored mode cannot prepare or republish')
    if not local_gguf or gguf_repository:
        _object(model_input, 'requester.model_input', fields, fields)
    if mode == 'source-cache':
        paths(model_input, ('source_directory',), 'requester.model_input', directory=True)
        if not DIGEST.fullmatch(_string(model_input['source_namespace'],
                                       'requester.model_input.source_namespace')):
            _fail('requester.model_input.source_namespace', 'expected sha256 digest')
        if not (Path(model_input['source_directory']) / 'cache-identity.json').is_file():
            _fail('requester.model_input.source_directory', 'source cache marker is missing')
        catalog = _object(requester.get('catalog', {}), 'requester.catalog')
        publication = _object(catalog.get('publication', {}), 'requester.catalog.publication')
        if 'stored_part_material_bytes' in publication:
            _fail('requester.catalog.publication.stored_part_material_bytes',
                  'multipart publication requires publish-stored mode')
    if (not local_gguf or gguf_repository) and mode in ('source', 'publish-stored', 'stored'):
        forbidden_modes = {'model_repository', 'encrypted_repository'}
        if not cache_prepare:
            forbidden_modes.add('cache_compatibility')
        if requester.keys() & forbidden_modes:
            _fail('requester.model_input', 'cannot combine model publication modes')
        target = _object(model_input['repo_target'], 'requester.model_input.repo_target',
                         {'repo_node', 'provider_identity', 'service_prefix'},
                         {'repo_node', 'provider_identity', 'service_prefix'})
        for key, value in target.items():
            _name(value, 'requester.model_input.repo_target.' + key)
        _bind(target, 'service_prefix', network.get('repo_service'),
              'requester.model_input.repo_target.service_prefix', name=True)
        paths(model_input, ('private_handle_file',), 'requester.model_input', exists=mode == 'stored')
        catalog = _object(requester.get('catalog'), 'requester.catalog')
        publication = _object(catalog.get('publication', {}), 'requester.catalog.publication')
        if 'stored_part_material_bytes' in publication:
            field = 'requester.catalog.publication.stored_part_material_bytes'
            if _integer(publication['stored_part_material_bytes'], field, 3) > 96480000000:
                _fail(field, 'exceeds the native part material budget')
            if mode == 'source':
                _fail(field, 'multipart publication requires publish-stored mode')
            if mode == 'publish-stored' and 'publication_ms' not in limits:
                _fail('requester.limits.publication_ms', 'required for multipart publication')
        source = _object(catalog.get('source'), 'requester.catalog.source')
        if gguf_repository:
            if publication or source.keys() & {'file', 'initializer_file'} or wan is not None:
                _fail('requester.catalog', 'GGUF chat requires the folder catalog')
            if mode == 'publish-stored':
                _object(source, 'requester.catalog.source', required={'gguf_folder'})
                paths(source, ('gguf_folder',), 'requester.catalog.source', directory=True)
            elif 'gguf_folder' in source:
                _fail('requester.catalog.source', 'stored mode cannot use a local GGUF folder')
        if mode in ('source', 'publish-stored'):
            paths(model_input, ('preparation_state_file',), 'requester.model_input', exists=False)
            if model_input['private_handle_file'] == model_input['preparation_state_file']:
                _fail('requester.model_input', 'preparation state and private handle must be distinct')
        elif source.keys() & {'file', 'initializer_file'}:
            _fail('requester.catalog.source', 'stored mode cannot read source files')
    core = requester.setdefault("core", {})
    paths(core, ("trust_schema_file",), "requester.core")
    bind(core, {"requester_identity": requester_identity, "authority_identity": controller,
                "group": network["group"]}, "requester.core")
    bind(core, {"trust_schema_file": security["trust_schema"]}, "requester.core", False)
    request = requester.setdefault('request', {})
    # The runtime requires explicit task and adapter composition identity; supply
    # neutral defaults when the deployment omits them.
    request.setdefault('schema', 'ndnsf-di-native-request-runtime-v1')
    request.setdefault('task', 'inference')
    for digest in ('adapter_composition_digest', 'task_descriptor_digest',
                   'input_layout_digest', 'security_policy_digest'):
        request.setdefault(digest, 'sha256:' + '0' * 64)
    bind(request, {'service': network['service']}, 'requester.request')
    publication = requester.get('catalog', {}).get('publication', {})
    if 'tokenizer_digest' in publication:
        field = 'requester.catalog.publication.tokenizer_digest'
        tokenizer_digest = _string(publication['tokenizer_digest'], field)
        if not DIGEST.fullmatch(tokenizer_digest) or request.get('tokenizer_digest') != tokenizer_digest:
            _fail(field, 'must match the request tokenizer sha256 digest')
        if mode in ('source', 'publish-stored', 'source-cache'):
            _string(request.get('tokenizer_file'), 'requester.request.tokenizer_file')
            paths(request, ('tokenizer_file',), 'requester.request')
    if mode == 'publish-stored':
        # The publish-only path returns before the general offer_admission block,
        # so its policy schema marker must be supplied here as well.
        if "offer_admission" in requester:
            admission = _object(requester["offer_admission"], "requester.offer_admission")
            policy = _object(admission.setdefault("policy", {}),
                             "requester.offer_admission.policy")
            policy.setdefault("schema", "spec180-provider-offer-trust-v1")
        if 'catalog' in requester:
            catalog = _object(requester['catalog'], 'requester.catalog')
            if 'source' in catalog:
                paths(catalog['source'], ('file', 'initializer_file'), 'requester.catalog.source',
                      optional=True)
        paths(requester, ('statistics_file',), 'requester', exists=False)
        return
    if wan is None:
        _array(requester.get("turns"), "requester.turns", True)
    grant = requester.setdefault("grant", {})
    _object(grant, "requester.grant", required={
        "requester_private_key_file", "authority_public_key_file", "protection_epoch"})
    _string(grant["protection_epoch"], "requester.grant.protection_epoch")
    if grant.keys() & {"authority_private_key_file", "content_key_file", "content_key_id"}:
        _fail("requester.grant", "issuer private inputs cannot belong to requester")
    bind(grant, {"authority_identity": authority_identity,
                 "authority_service": network["artifact_service"]}, "requester.grant")
    paths(grant, ("requester_private_key_file", "authority_public_key_file"), "requester.grant")
    paths(request, ("options_file",), "requester.request")
    if "offer_admission" in requester:
        admission = _object(requester["offer_admission"], "requester.offer_admission")
        # NativeOfferAdmission parses the policy object and requires its schema
        # marker; supply the maintained default when the deployment omits it.
        policy = _object(admission.setdefault("policy", {}), "requester.offer_admission.policy")
        policy.setdefault("schema", "spec180-provider-offer-trust-v1")
        keys = _object(admission.get("public_key_files", {}), "requester.offer_admission.public_key_files")
        paths(keys, tuple(keys), "requester.offer_admission.public_key_files")
    if "catalog" in requester:
        catalog = _object(requester["catalog"], "requester.catalog")
        if "source" in catalog:
            paths(catalog["source"], ("file", "initializer_file"), "requester.catalog.source",
                  optional=mode == 'source')
    if "model_repository" in requester:
        target = _object(requester["model_repository"], "requester.model_repository",
                         {"repo_node", "provider_identity", "service_prefix"},
                         {"repo_node", "provider_identity", "service_prefix"})
        for key, value in target.items():
            _name(value, "requester.model_repository." + key)
        _bind(target, "service_prefix", network.get("repo_service"),
              "requester.model_repository.service_prefix", name=True)
    for key in ("repository", "encrypted_repository"):
        if key in requester:
            paths(requester[key], ("path",), "requester." + key, exists=False, directory=True)
    if "source_cache_path" in requester.get("repository", {}):
        paths(requester["repository"], ("source_cache_path",), "requester.repository",
              exists=False, directory=True)
    paths(requester, ("statistics_file",), "requester", exists=False)
    for turn in requester.get("turns", []):
        _object(turn, "requester.turns", required={"input_file", "options_file", "output_file"})
        paths(turn, ("input_file", "options_file"), "requester.turns")
        paths(turn, ("output_file", "checkpoint_output_file"), "requester.turns", exists=False)
    # Two independent requests reuse one PreparedModel but own separate
    # generation state.  Only the shape of the field is enforced here; the
    # native requester owns sequencing, cancellation and request identity.
    independent = _boolean(request.get("independent_requests", False),
                           "requester.request.independent_requests")
    workload = request.get("workload")
    if request.get("generation_mode") == "TOKEN_FINAL":
        if (requester.keys() & {"conversation", "kv_handoff", "stream_oracle"} or
                request.get("output_mode", "FULL") != "FULL" or
                requester.get("model_input", {}).get("mode") == "stored"):
            _fail("requester.request.generation_mode",
                  "TOKEN_FINAL requires a full result without conversation, KV or stored input")
    if "workload" in request:
        field = "requester.request.workload"
        workload = _object(workload, field, {"mode", "concurrency", "interval_ms"},
                           {"mode", "concurrency"})
        if workload["mode"] not in ("open-loop", "closed-loop"):
            _fail(field + ".mode", "expected open-loop or closed-loop")
        concurrency = _integer(workload["concurrency"], field + ".concurrency", minimum=1)
        interval = _integer(workload.get("interval_ms", 0), field + ".interval_ms", minimum=0)
        if concurrency > 32 or interval > 60000 or (workload["mode"] == "open-loop" and not interval):
            _fail(field, "invalid concurrency or arrival interval")
        if (independent or wan is not None or requester.keys() & {"conversation", "kv_handoff",
                "stream_oracle"} or request.get("input_transport", "INLINE") != "INLINE" or
                request.get("output_mode", "FULL") != "FULL" or
                request.get("generation_mode") == "TOKEN_STREAMING" or
                request.get("application_request_id")):
            _fail(field, "requires independent inline full-result turns")
        if not 1 <= len(requester["turns"]) <= 1024:
            _fail(field, "requires 1–1024 turns")
    if independent or workload:
        if requester.keys() & {"conversation", "kv_handoff"}:
            _fail("requester.request.independent_requests",
                  "cannot be combined with conversation or kv_handoff")
        turns = requester.get("turns", [])
        if independent and len(turns) != 2:
            _fail("requester.request.independent_requests", "requires exactly two turns")
        for turn in turns:
            if turn.keys() & {"conversation_id", "checkpoint_output_file"}:
                _fail("requester.turns",
                      "independent requests forbid conversation_id and checkpoint_output_file")
        outputs = [turn["output_file"] for turn in turns]
        if "statistics_file" in requester:
            outputs.insert(0, requester["statistics_file"])
        if len(set(outputs)) != len(outputs):
            _fail("requester.turns", "independent request outputs must be unique")
    elif (operation == 'run' and len(requester.get("turns", [])) > 1
          and "conversation" not in requester):
        _fail("requester.turns", "multiple turns require conversation or an independent request mode")
    if "conversation" in requester:
        conversation = _object(requester["conversation"], "requester.conversation",
                               required={"journal", "owner"})
        _bind(conversation, "schema", "ndnsf-di-native-conversation-v1", "requester.conversation.schema")
        journal = _object(conversation["journal"], "requester.conversation.journal",
                          required={"state_root", "identity", "keys"})
        _string(journal["identity"], "requester.conversation.journal.identity")
        if journal["identity"] in (".", "..") or any(c in journal["identity"] for c in "/\\"):
            _fail("requester.conversation.journal.identity", "expected one directory component")
        paths(journal, ("state_root",), "requester.conversation.journal", exists=False, directory=True)
        for key in _array(journal["keys"], "requester.conversation.journal.keys", True):
            _object(key, "requester.conversation.journal.keys", required={"id", "file"})
            _string(key["id"], "requester.conversation.journal.keys.id")
            paths(key, ("file",), "requester.conversation.journal.keys")
        owner = _object(conversation["owner"], "requester.conversation.owner")
        bind(owner, {"requester_identity": requester_identity,
                     "service_name": network["service"]}, "requester.conversation.owner")
        digest = _string(request.get("security_policy_digest"), "requester.request.security_policy_digest")
        if not DIGEST.fullmatch(digest):
            _fail("requester.request.security_policy_digest", "expected sha256 digest")
        bind(owner, {"security_domain_digest": digest}, "requester.conversation.owner", False)
        if "turn" in conversation:
            turn = _object(conversation["turn"], "requester.conversation.turn")
            if "retention_deadline_ms" in turn and "retention_duration_ms" in turn:
                _fail("requester.conversation.turn", "retention deadline and duration are mutually exclusive")
            for key in ("retention_deadline_ms", "retention_duration_ms"):
                if key in turn:
                    value = _integer(turn[key], "requester.conversation.turn." + key)
                    maximum = 3600000 if key == "retention_duration_ms" else 2**64 - 1
                    if value > maximum:
                        _fail("requester.conversation.turn." + key, "exceeds native retention limit")
            paths(turn, ("parent_state_file",), "requester.conversation.turn")
        paths(conversation, ("checkpoint_output_file",), "requester.conversation", exists=False)


def _translate_authority(authority_config, network, security, controller, requester_identity,
                         authority_identity, paths, bind):
    _bind(authority_config, "schema", "ndnsf-di-native-authority-v1", "artifact_authority.schema")
    authority = authority_config.setdefault("authority", {})
    _object(authority, "artifact_authority.authority", required={
        "authority_private_key_file", "content_key_file",
        "recipient_public_key_files", "allowed_model_manifests", "content_key_id", "protection_epoch"})
    _string(authority["protection_epoch"], "authority.protection_epoch")
    paths(authority, ("trust_schema_file", "authority_private_key_file", "requester_public_key_file",
                      "content_key_file"), "artifact_authority.authority")
    if 'requester_public_key_files' in authority:
        if 'requester_identity' in authority or 'requester_public_key_file' in authority:
            _fail('artifact_authority.authority', 'requester registry conflicts with legacy fields')
        requesters = _object(authority['requester_public_key_files'],
                             'authority.requester_public_key_files')
        if not requesters or len(requesters) > 4096:
            _fail('authority.requester_public_key_files', 'expected 1 to 4096 requesters')
        identities = {_name(name, 'authority.requester_public_key_files.identity')
                      for name in requesters}
        if len(identities) != len(requesters):
            _fail('authority.requester_public_key_files', 'duplicate canonical requester identity')
        if _name(requester_identity, 'requester.identity') not in identities:
            _fail('authority.requester_public_key_files', 'current requester is not authorized')
        paths(requesters, tuple(requesters), 'authority.requester_public_key_files')
    else:
        if 'requester_public_key_file' not in authority:
            _fail('artifact_authority.authority', 'missing requester_public_key_file')
        bind(authority, {'requester_identity': requester_identity}, 'artifact_authority.authority')
    bind(authority, {"identity": authority_identity,
                     "controller_identity": controller, "group": network["group"],
                     "service": network["artifact_service"]}, "artifact_authority.authority")
    bind(authority, {"trust_schema_file": security["trust_schema"]}, "artifact_authority.authority", False)
    if "recipient_public_key_files" in authority:
        keys = _object(authority["recipient_public_key_files"], "authority.recipient_public_key_files")
        paths(keys, tuple(keys), "authority.recipient_public_key_files")


def _check_installed_files(release, ledger, by_kind, *, image_root=None, extra_programs=()):
    programs = {"controller": "App_ServiceController", "artifact-authority": "DI_NativeArtifactAuthority",
                "requester": "DI_NativeRequester", "provider": "di-native-provider",
                "repo": "DistributedRepoServer"}
    prefix = Path(release["prefix"])
    def observed(path):
        return image_root / path.relative_to('/') if image_root is not None else path
    required = {prefix / "bin" / executable for kind, executable in programs.items()
                if any(not actor["external"] for actor in by_kind[kind])}
    required.update(prefix / program for program in extra_programs)
    if any(not actor["external"] for actors in by_kind.values() for actor in actors):
        required.add(prefix / "bin/ndnsf-identity-check")
    if any(not actor["external"] for actor in by_kind["provider"]):
        required.add(prefix / "libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker")
    if any(not actor['external'] and actor.get('resources', {}).get('gpu_devices')
           for actors in by_kind.values() for actor in actors):
        required.add(prefix / 'libexec/ndnsf-di/ndnsf-di-device-query')
    for identity in required:
        row = ledger["files"].get(str(identity), {})
        path = observed(identity)
        installed = row.get("installed", {}) if isinstance(row, dict) else {}
        if installed.get("kind") != "file" or not path.is_file() or path.is_symlink():
            _fail("release.manifest", "required installed executable missing: " + path.name)
        if (_digest_file(path) != installed.get("sha256") or
                not os.access(path, os.X_OK) or
                stat.S_IMODE(path.stat().st_mode) != installed.get("mode")):
            _fail("release.manifest", "installed executable identity/mode mismatch: " + path.name)
    for library in ("libndn-service-framework.so", "libndnsf-distributed-inference.so"):
        identity = prefix / "lib" / library
        path = observed(identity)
        row = ledger["files"].get(str(identity), {})
        installed = row.get("installed", {}) if isinstance(row, dict) else {}
        if installed.get("kind") == "symlink":
            target = installed.get("target")
            if not isinstance(target, str) or Path(target).name != target or not path.is_symlink():
                _fail("release.manifest", "invalid library link: " + library)
            if Path(os.readlink(path)) != Path(target):
                _fail("release.manifest", "library link identity mismatch: " + library)
            path = path.parent / target
            row = ledger["files"].get(str(identity.parent / target), {})
            installed = row.get("installed", {}) if isinstance(row, dict) else {}
        if installed.get("kind") != "file" or not path.is_file() or path.is_symlink():
            _fail("release.manifest", "required installed library missing: " + library)
        if (_digest_file(path) != installed.get("sha256") or
                not os.access(path, os.R_OK) or
                stat.S_IMODE(path.stat().st_mode) != installed.get("mode")):
            _fail("release.manifest", "installed library identity mismatch: " + library)


def check_deployment(path):
    """Return a nonsecret structural check summary, never a runtime READY claim."""
    config = load_deployment(path)
    encoded = json.dumps(config, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return {
        "schema": "ndnsf-di-deployment-check-v1",
        "status": "CONFIGURATION_CHECKED",
        "deployment_id": config["deployment_id"],
        "configuration_digest": "sha256:" + hashlib.sha256(encoded).hexdigest(),
        "platform": config["platform"]["kind"],
        "nodes": len(config["nodes"]),
        "owned_actors": sum(not actor["external"] for actor in config["actors"]),
        "external_actors": sum(actor["external"] for actor in config["actors"]),
        "native_admission": "NOT_RUN",
        "readiness": "NOT_RUN",
    }
