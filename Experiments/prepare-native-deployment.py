#!/usr/bin/env python3
"""Prepare fresh experiment inputs using a selected installed native prefix.

This creates credentials and configuration, then runs read-only cluster check.
It never starts actors, copies an earlier deployment, or grants runtime permission.
"""
import argparse
import configparser
from datetime import datetime, timezone
import hashlib
from itertools import accumulate
import json
import math
import os
from pathlib import Path
import re
import secrets
import shlex
import socket
import struct
import shutil
import signal
import stat
import subprocess
import sys
import tempfile

from model_assets import (contained_file, file_digest, prepare_source_cache, read_json,
                          validate_manifest, verify_file)
from qwen_catalog_layout import (LayoutError, declared_qwen_layout_roles, derive_catalog,
                                 validate_catalog_layout)
from native_probe_validation_links import render_anchored_probe_validation_schema
from TigerCluster.runtime.processes import run_finite_application

REPO_OPERATIONS = ("STORE", "FETCH", "STATUS", "MANIFEST", "STORE_RANGE", "COMMIT_RANGES",
                   "ABORT_RANGES", "INSERT", "FETCH_RANGE", "USER_STORAGE_GRANT",
                   "USER_STORAGE_USAGE", "USER_STORAGE_LIST", "USER_STORAGE_DELETE")
NATIVE_PROGRAMS = ("App_ServiceController", "DI_NativeArtifactAuthority", "DI_NativeRequester",
                   "di-native-provider", "DistributedRepoServer", "ndnsf-identity-check",
                   "ndnsf-di-tokenize-input", "ndnsf-di")
TP_PROFILE = "qwen06b-tp-cpu"
HYBRID_PROFILE = "qwen06b-hybrid-cpu-distributed"
PIPELINE_PROFILES = ("qwen06b-pp-cpu-colocated", "qwen06b-pp-cpu-distributed",
                     "qwen06b-single-cpu")
PIPELINE_PROFILE_FILE = "profiles/qwen06b-pp-cpu.json"
TP_CUDA_PROFILE = "qwen06b-tp-cuda"
PIPELINE_CUDA_PROFILES = ("qwen06b-pp-cuda-colocated", "qwen06b-pp-cuda-distributed")
SINGLE_CUDA_PROFILE = "qwen06b-single-cuda"
HYBRID_CUDA_PROFILE = "qwen06b-hybrid-cuda-distributed"
QWEN4B_TP_CUDA_PROFILE = "qwen4b-tp-cuda"
PIPELINE_CUDA_PROFILE_FILE = "profiles/qwen06b-pp-cuda.json"
WIRED_PROFILE = "profiles/qwen06b-wired-star-cpu.json"
WIRED_SINGLE = "qwen06b-wired-star-full-cpu"
WIRED_TP = "qwen06b-wired-star-tp-cpu"
WIRED_VARIANTS = (WIRED_TP, "qwen06b-wired-star-pp-cpu", WIRED_SINGLE)
WIRED_FULL_CATALOG = "fixtures/native-deployment/qwen06b-full-catalog.json"
PREPARATION_RESOURCES = (
    "prepare-native-deployment.py", "model_assets.py", "native_probe_validation_links.py",
    "native_qwen_transfer_profile.py",
    "TigerCluster/runtime/processes.py", "profiles/qwen06b-tp-cpu.json",
    PIPELINE_PROFILE_FILE,
    "recipes/qwen3-0.6b-int4.json", "recipes/qwen3-4b-q4f16.json",
    "fixtures/native-deployment/qwen06b-catalog.json",
    "fixtures/native-deployment/qwen06b-generation-options.json",
    "fixtures/native-deployment/two-provider.conf",
    "fixtures/native-deployment/three-node-pipeline.conf",
)

# CUDA inputs are validated only for a CUDA profile so the CPU prefix ledger
# (installed by the maintained installer) is not required to carry them.
CUDA_PROFILE_RESOURCES = (
    "fixtures/native-deployment/four-provider.conf",
    "profiles/qwen06b-tp-cuda.json",
    "profiles/qwen06b-pp-cuda.json",
    "fixtures/native-deployment/qwen06b-catalog-cuda.json",
    "profiles/qwen4b-tp-cuda.json",
    "fixtures/native-deployment/qwen4b-catalog-cuda.json",
    "fixtures/native-deployment/qwen4b-generation-options.json",
)
CUDA_PROFILES = (TP_CUDA_PROFILE, QWEN4B_TP_CUDA_PROFILE, *PIPELINE_CUDA_PROFILES,
                 SINGLE_CUDA_PROFILE, HYBRID_CUDA_PROFILE)


def digest(data):
    return "sha256:" + hashlib.sha256(data).hexdigest()


def write_json(path, value):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with path.open("x") as stream:
        json.dump(value, stream, sort_keys=True, separators=(',', ':'))
        stream.write("\n")


def installed_inputs(prefix, profile_resources=(), *, prepare_source_cache=False):
    """Early delivery check against the installer's existing receipt, before key creation."""
    receipt = prefix / "share/ndnsf/stack-install-manifest.json"
    ledger = read_json(receipt, max_bytes=64 * 1024 * 1024)
    if ledger.get("schema") != 1 or not isinstance(ledger.get("files"), dict):
        raise ValueError("DEPLOYMENT_INSTALL_RECEIPT_INVALID")
    paths = [prefix / "bin" / name for name in NATIVE_PROGRAMS
             if not prepare_source_cache or name != "DistributedRepoServer"]
    if prepare_source_cache:
        paths.append(prefix / "bin/di-prepare-model-cache")
    paths += [prefix / "libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker"]
    paths += [prefix / "lib" / name for name in (
        "libndn-service-framework.so", "libndnsf-distributed-inference.so")]
    paths += [prefix / "share/ndnsf/Experiments" / name for name in (*PREPARATION_RESOURCES, *profile_resources)]
    if (prefix / 'libexec/ndnsf-python') in (prefix / 'bin/ndnsf-di').resolve().parents:
        paths.append(prefix / 'libexec/ndnsf-python/pyvenv.cfg')
    for path in paths:
        row = ledger["files"].get(str(path), {}).get("installed", {})
        if path.is_symlink():
            if row.get("kind") != "symlink" or os.readlink(str(path)) != row.get("target"):
                raise ValueError("DEPLOYMENT_INSTALLED_LINK_MISMATCH: " + str(path))
            path = path.resolve(strict=True)
            path.relative_to(prefix)
            row = ledger["files"].get(str(path), {}).get("installed", {})
        if (row.get("kind") != "file" or not path.is_file() or
                stat.S_IMODE(path.stat().st_mode) != row.get("mode") or
                file_digest(path) != row.get("sha256")):
            raise ValueError("DEPLOYMENT_INSTALLED_FILE_MISMATCH: " + str(path))
        if path.parent.name in ("bin", "ndnsf-di") and not os.access(str(path), os.X_OK):
            raise ValueError("DEPLOYMENT_INSTALLED_EXECUTABLE_REQUIRED: " + str(path))
    return receipt


def operator_interpreter(prefix):
    with (prefix / 'bin/ndnsf-di').open('rb') as console:
        line = console.readline(4096).decode()
    if not line.startswith('#!'):
        raise ValueError('DEPLOYMENT_OPS_CONSOLE_SHEBANG_MISSING')
    command = shlex.split(line[2:])
    if (len(command) != 1 or not Path(command[0]).is_absolute() or
            not Path(command[0]).name.startswith('python') or not os.access(command[0], os.X_OK)):
        raise ValueError('DEPLOYMENT_OPS_CONSOLE_REQUIRES_ABSOLUTE_PYTHON_INTERPRETER')
    # Preserve the venv executable path rather than resolving it to base Python.
    return Path(command[0])


def platform_facilities(interpreter, env):
    code = '''
import hashlib,json,sys
from pathlib import Path
import mininet,minindn
from mininet.node import Host
from minindn.minindn import Minindn
from importlib import metadata
rows=[]
for name,module in [('mininet',mininet),('minindn',minindn)]:
    root=Path(module.__file__).resolve().parent
    files=sorted(root.rglob('*.py'))
    size=sum(path.stat().st_size for path in files)
    if len(files)>512 or size>8*1024*1024:
        raise RuntimeError('PLATFORM_SOURCE_BOUND_EXCEEDED:'+name)
    identity=[(str(path.relative_to(root)),hashlib.sha256(path.read_bytes()).hexdigest()) for path in files]
    try:version=metadata.version(name)
    except metadata.PackageNotFoundError:version=None
    rows.append(dict(module=name,directory=str(root),distributionVersion=version,fileCount=len(files),
        sourceBytes=size,treeSha256=hashlib.sha256(json.dumps(identity,separators=(',',':')).encode()).hexdigest()))
print(json.dumps(dict(python=sys.version.split()[0],modules=rows,rootRequiredForLaunch=True)))
'''
    with tempfile.TemporaryDirectory(prefix='ndnsf-platform-check-') as directory:
        root = Path(directory)
        return json.loads(run([interpreter, '-I', '-B', '-c', code],
                              dict(env, HOME=str(root)), root))


def run(argv, env, cwd, *, binary=False, seconds=60):
    cleanup = []
    with tempfile.TemporaryFile(dir=str(cwd)) as output, tempfile.TemporaryFile(dir=str(cwd)) as errors:
        try:
            run_finite_application(Path(argv[0]).name, [str(item) for item in argv], errors,
                cleanup, seconds=seconds, env=env, stdout=output, cwd=str(cwd))
        except Exception as error:
            errors.seek(max(0, errors.seek(0, os.SEEK_END) - 4000))
            raise ValueError("DEPLOYMENT_INPUT_COMMAND_FAILED {}: {}: {}".format(
                Path(argv[0]).name, error, errors.read().decode(errors="replace"))) from error
        if any(row['forced'] or not row['reaped'] or row['error'] for row in cleanup):
            raise ValueError("DEPLOYMENT_INPUT_CHILD_NOT_CLEANLY_DRAINED")
        output.seek(0)
        value = output.read(4 * 1024 * 1024 + 1)
        if len(value) > 4 * 1024 * 1024:
            raise ValueError("DEPLOYMENT_INPUT_OUTPUT_BOUND_EXCEEDED")
        return value if binary else value.decode()


def slurm_image_command(placement, home, argv, read_only=(), *, env):
    platform = placement["platform"]
    workdir = env["TMPDIR"]
    for path in (home, workdir, *read_only):
        if not Path(path).is_absolute() or any(char in str(path) for char in ",:\n"):
            raise ValueError("DEPLOYMENT_IMAGE_BIND_PATH_INVALID")
    # Forward the Apptainer scratch settings explicitly for isolated credential subprocesses.
    scratch = dict(TMPDIR=workdir, APPTAINER_TMPDIR=env.get("APPTAINER_TMPDIR", workdir))
    scratch.update((key, env[key]) for key in ("APPTAINER_CACHEDIR", "APPTAINER_DISABLE_CACHE")
                   if key in env)
    command = ["/usr/bin/env", *(f"{key}={value}" for key, value in scratch.items()),
               platform["apptainer"], "exec", "--cleanenv", "--containall",
               "--no-mount", "cwd,hostfs,bind-paths", "--pwd", "/",
               "--workdir", str(workdir), "--home", f"{home}:{home}"]
    for path in read_only:
        command.extend(("--bind", f"{path}:{path}:ro"))
    return [*command, platform["sif"], *argv]


def check_slurm_image_inputs(placement, resources, env, *, seconds=None):
    """Authenticate the image and its preparation resources before creating keys."""
    platform, release = placement["platform"], placement["release"]
    prefix = Path(release["prefix"])
    receipt = Path(release["manifest"])
    validator = resources / "TigerCluster/adapters/slurm-apptainer/scripts/validate-local-sif-build-record.py"
    with tempfile.TemporaryDirectory(prefix="ndnsf-preparation-image-", dir=env["TMPDIR"]) as temporary:
        home = Path(temporary)
        # The validator streams the entire multi-GiB SIF from shared storage.
        # Keep the smaller manifest read and explicit caller deadlines unchanged.
        run([sys.executable, validator, "--record", platform["build_record"], "--sif",
             platform["sif"], "--expected-sha256", platform["sif_sha256"],
             "--purpose", "deployment"], env, home, seconds=600 if seconds is None else seconds)
        expected = run(slurm_image_command(placement, home, [
            "/bin/cat", prefix / "share/ndnsf/stack-install-manifest.json"
        ], env=env), env, home, binary=True, seconds=60 if seconds is None else seconds)
    if receipt.stat().st_size != len(expected) or receipt.read_bytes() != expected:
        raise ValueError("DEPLOYMENT_IMAGE_INSTALL_RECEIPT_MISMATCH")
    ledger = json.loads(expected)
    if ledger.get("schema") != 1 or not isinstance(ledger.get("files"), dict):
        raise ValueError("DEPLOYMENT_INSTALL_RECEIPT_INVALID")
    for name in PREPARATION_RESOURCES:
        if name == Path(__file__).name:
            continue
        row = ledger["files"].get(str(prefix / "share/ndnsf/Experiments" / name), {}).get("installed", {})
        if row.get("kind") != "file" or row.get("sha256") != file_digest(contained_file(resources, name)):
            raise ValueError("DEPLOYMENT_IMAGE_RESOURCE_MISMATCH: " + name)
    return receipt


def ed25519_key(openssl, stem, public, env, root):
    private = stem.with_name(stem.name + "-private.pem")
    run([openssl, "genpkey", "-algorithm", "ED25519", "-out", private], env, root)
    run([openssl, "pkey", "-in", private, "-pubout", "-out", public], env, root)
    der = run([openssl, "pkey", "-in", private, "-pubout", "-outform", "DER"],
              env, root, binary=True)
    # RFC 8410 Ed25519 SubjectPublicKeyInfo, with its exact 32-byte public key.
    if len(der) != 44 or der[:12] != bytes.fromhex("302a300506032b6570032100"):
        raise ValueError("DEPLOYMENT_ED25519_PUBLIC_KEY_ENCODING_INVALID")
    return private, public, digest(der[12:])


def policy_text(identities, network, provider_roles, *, selection_providers=()):
    """Controller policy for one prepared native deployment.

    DI registers its inference service with `CollaborationAuthorization::BaseService`,
    so the layout (stage/rank) is no longer part of service policy: a Provider is
    authorized by the plain service grant and the signed assignment decides what it
    executes. The Provider identities come from the deployment roster.

    Deployment order matters when rolling this out: a Provider still built against
    the previous registration semantics keeps `ControllerRole`, and it refuses a
    DI assignment with "lacks controller-authorized collaboration role" once this
    policy stops carrying the synthetic grants. Upgrade the Provider binaries
    first, then issue the new policy. The reverse direction is safe: a new
    Provider only needs the service grant, which the old policy still contains.
    """
    repo_services = ([network["repo_service"] + "/" + op for op in REPO_OPERATIONS]
                     if "repo" in identities else [])
    def rule(kind, identity, services):
        return "{}-policy {{ for {} allow {{ {} }} }}".format(kind, identity, "\n".join(services))
    probe = ["/NDNSF/Network/Probe/v1"]
    # Every deployment identity may measure its own path to the Repo. Keep this
    # grant separate from storage operations and delegated peer measurements.
    repo_probe = [network["repo_service"] + "/PROBE"] if repo_services else []
    providers = ([rule("provider", identities["repo"], repo_services + probe + repo_probe)]
                 if repo_services else [])
    providers.append(rule("provider", identities["authority"], [network["artifact_service"]]))
    lease_services = ["/Inference/Control/Lease"]
    for actor in provider_roles:
        providers.append(rule("provider", identities[actor], [network["service"]] +
            probe + (lease_services if actor in selection_providers else [])))
    users = [rule("user", identities["requester"], repo_services + repo_probe + [
        network["service"], network["artifact_service"]] + probe +
        (lease_services if selection_providers else []))]
    if repo_services:
        users += [rule("user", identity, (repo_services if actor in provider_roles else []) +
                       repo_probe) for actor, identity in identities.items() if actor != "requester"]
    return ("name " + identities["controller"] + "/NDNSF/ControllerPolicy/v1\n" +
            "provider-policies {\n" + "\n".join(providers) + "\n}\n" +
            "user-policies {\n" + "\n".join(users) + "\n}\n")


def cuda_runtime_parameters(options):
    """Translate a CUDA profile runtime option block into Provider parameters."""
    if options is None:
        return {}
    if (not isinstance(options, dict) or not options or
            not set(options) <= {"arenaExtendStrategy", "gpuMemLimitMb"}):
        raise ValueError("DEPLOYMENT_CUDA_RUNTIME_OPTIONS_INVALID")
    strategy = options.get("arenaExtendStrategy")
    limit_mb = options.get("gpuMemLimitMb")
    if strategy is not None and strategy not in ("kSameAsRequested", "kNextPowerOfTwo"):
        raise ValueError("DEPLOYMENT_CUDA_RUNTIME_OPTIONS_INVALID")
    if limit_mb is not None and (type(limit_mb) is not int or limit_mb <= 0 or limit_mb > 65536):
        raise ValueError("DEPLOYMENT_CUDA_RUNTIME_OPTIONS_INVALID")
    result = {}
    if strategy is not None:
        result["cuda-arena-strategy"] = strategy
    if limit_mb is not None:
        result["cuda-gpu-mem-limit-mb"] = limit_mb
    return result


def load_profile(resources, name):
    cuda_profiles = (*PIPELINE_CUDA_PROFILES, SINGLE_CUDA_PROFILE, HYBRID_CUDA_PROFILE)
    if name in (TP_PROFILE, TP_CUDA_PROFILE):
        return read_json(resources / f"profiles/{name}.json"), None
    if name == QWEN4B_TP_CUDA_PROFILE:
        return read_json(resources / f"profiles/{name}.json"), None
    if name in (*PIPELINE_PROFILES, HYBRID_PROFILE, *cuda_profiles):
        base = TP_CUDA_PROFILE if name in cuda_profiles else TP_PROFILE
        variants_file = (PIPELINE_CUDA_PROFILE_FILE
                         if base == TP_CUDA_PROFILE else PIPELINE_PROFILE_FILE)
    else:
        raise ValueError("DEPLOYMENT_PROFILE_UNKNOWN")
    profile = read_json(resources / f"profiles/{base}.json")
    variants = read_json(contained_file(resources, variants_file))
    if (variants["schema"] != "ndnsf-qwen-pipeline-experiment-profiles-v1" or
            variants["baseProfile"] != profile["id"]):
        raise ValueError("DEPLOYMENT_PIPELINE_PROFILE_BASE_MISMATCH")
    layout = variants["profiles"][name]
    if not re.fullmatch(r"sha256:[0-9a-f]{64}", layout.get("planningGraphDigest", "")):
        raise ValueError("DEPLOYMENT_PIPELINE_GRAPH_DIGEST_INVALID")
    turns = layout.get("turnCount", variants["turnCount"])
    profile["id"] = name
    if name not in (HYBRID_PROFILE, HYBRID_CUDA_PROFILE):
        profile["budgets"]["storageBytes"] = variants["storageBytes"]
    profile["turns"] = profile["turns"][:turns]
    for field in ("inputTokens", "maxNewTokens", "expectedCommittedPrefix"):
        profile["rendering"][field] = profile["rendering"][field][:turns]
    if "cudaRuntimeOptions" in layout:
        profile["cudaRuntimeOptions"] = layout["cudaRuntimeOptions"]
    return profile, layout


def apply_benchmark_turns(profile, path):
    workload = read_json(path)
    if (not isinstance(workload, dict) or
            workload.get("schema") != "ndnsf-di-benchmark-turns-v1" or
            set(workload) != {"schema", "turns", "rendering"}):
        raise ValueError("DEPLOYMENT_BENCHMARK_TURNS_INVALID")
    turns = workload["turns"]
    rendering = workload["rendering"]
    format_fields = ("userPrefix", "priorTurnSuffix", "assistantSuffix")
    if (not isinstance(rendering, dict) or
            set(rendering) != {*format_fields, "inputTokens", "maxNewTokens", "addSpecialTokens",
                               "bos", "sampling"} or
            any(not isinstance(rendering[field], str) for field in format_fields) or
            rendering["addSpecialTokens"] is not False or rendering["bos"] != "none" or
            rendering["sampling"] != "Greedy"):
        raise ValueError("DEPLOYMENT_BENCHMARK_RENDERING_INVALID")
    inputs = rendering["inputTokens"]
    limits = rendering["maxNewTokens"]
    if (not isinstance(turns, list) or not 1 <= len(turns) <= 8 or
            any(not isinstance(turn, str) or not turn for turn in turns) or
            any(not isinstance(counts, list) or len(counts) != len(turns) or
                any(type(count) is not int or count <= 0 for count in counts)
                for counts in (inputs, limits))):
        raise ValueError("DEPLOYMENT_BENCHMARK_TURNS_INVALID")
    profile["turns"] = turns
    turn_totals = (input_count + limit for input_count, limit in zip(inputs, limits))
    profile["rendering"] = dict(rendering, expectedCommittedPrefix=list(accumulate(turn_totals)))


def load_explicit_inputs(path, schema):
    """Verify the host inputs shared by explicit Slurm and local profiles."""
    path = path.absolute()
    if path.resolve(strict=True) != path or not path.is_file():
        raise ValueError("DEPLOYMENT_PROFILE_FILE_INVALID")
    profile = read_json(path)
    if profile.get("schema") != schema:
        raise ValueError("DEPLOYMENT_PROFILE_FILE_INVALID")
    if re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]*", profile.get("id", "")) is None:
        raise ValueError("DEPLOYMENT_PROFILE_FILE_INVALID")
    recipe, catalog, options = (
        read_json(verify_file(path.parent, profile[field]))
        for field in ("assetRecipe", "catalog", "generationOptions"))
    model = profile["model"]
    native_model = catalog["model"]
    if model["revision"] != recipe.get("revision"):
        raise ValueError("DEPLOYMENT_PROFILE_ASSET_REVISION_MISMATCH")
    for k, native in (("repository", "model_name"), ("revision", "source_revision"),
                      ("precision", "precision")):
        if model[k] != native_model[native]:
            raise ValueError("DEPLOYMENT_PROFILE_MODEL_CONTRACT_MISMATCH: " + k)
    if model["quantization"] != native_model.get("quantization_subtype", "none"):
        raise ValueError("DEPLOYMENT_PROFILE_MODEL_CONTRACT_MISMATCH: quantization")
    # NativeModelDescriptor omits the default subtype in its canonical form.
    if native_model.get("quantization_subtype") == "none":
        del native_model["quantization_subtype"]
    budget = profile["budgets"]["maxPreparedBytes"]
    if type(budget) is not int or budget <= 0:
        raise ValueError("DEPLOYMENT_PROFILE_PREPARATION_BUDGET_INVALID")
    retention = profile["budgets"]["conversationRetentionMs"]
    request_timeout = profile["budgets"]["requestTimeoutMs"]
    if (type(retention) is not int or type(request_timeout) is not int or
            not 0 < request_timeout < retention <= 3600000):
        raise ValueError("DEPLOYMENT_PROFILE_CONVERSATION_RETENTION_MUST_OUTLAST_REQUEST")

    cache_mib = profile["budgets"].get("artifactCacheMaxMiB")
    if "artifactCacheMaxMiB" in profile["budgets"] and (
            type(cache_mib) is not int or not 0 < cache_mib <= 2147483647):
        raise ValueError("DEPLOYMENT_PROFILE_ARTIFACT_CACHE_BUDGET_INVALID")
    return path, profile, recipe, catalog, options


def load_explicit_profile(path):
    """Load committed host inputs; native code owns plan and tensor admission."""
    path, profile, recipe, catalog, options = load_explicit_inputs(
        path, "ndnsf-experiment-profile-v1")
    split = catalog["splitter"]
    roles = split["roles"]
    degrees = split["tensor_degrees"]
    if degrees == [2] and len(roles) == 1:
        expected = [roles[0] + "/Tensor/Rank/" + str(rank) for rank in range(2)]
    elif degrees == [1, 1] and len(roles) == 2:
        expected = roles
    else:
        raise ValueError("DEPLOYMENT_PROFILE_TWO_PROVIDER_LAYOUT_REQUIRED")
    provider_roles = profile["providerRoles"]
    if (not isinstance(provider_roles, list) or len(provider_roles) != 2 or
            any(not isinstance(role, str) for role in provider_roles) or
            set(provider_roles) != set(expected)):
        raise ValueError("DEPLOYMENT_PROFILE_ROLE_MAP_INVALID")
    turns = profile["turns"]
    if (not isinstance(turns, list) or len(turns) != 2 or
            any(not isinstance(text, str) or not text for text in turns)):
        raise ValueError("DEPLOYMENT_PROFILE_REQUIRES_TWO_TURNS")
    rendering = profile["rendering"]
    if rendering["addSpecialTokens"] is not False or rendering["bos"] != "none":
        raise ValueError("DEPLOYMENT_PROFILE_RENDERING_CONTRACT_MISMATCH")
    return profile, recipe, catalog, options, expected


LOCAL_PROFILE_SCHEMA = "ndnsf-experiment-local-profile-v1"
LOCAL_BUDGET_FIELDS = ("maxPreparedBytes", "conversationRetentionMs", "requestTimeoutMs",
                       "permissionWaitMs", "noProgressMs", "publicationMarginBytes",
                       "storageBytes", "bootstrapMs", "largeDataImsLimit")
LOCAL_PLATFORMS = ("host", "minindn")
MAX_FROZEN_TOKENS = 16 * 1024


def encode_native_input_bundle(token_ids, tensor_name="input_ids"):
    """Encode one int64 input tensor with the maintained NDITB001 framing.

    The host writes only the frozen experiment input; the native runtime still
    decodes and admits it through the one maintained TensorBundleCodec.
    """
    payload = struct.pack("<%dq" % len(token_ids), *token_ids)
    name = tensor_name.encode("utf-8")
    return (b"NDITB001" + struct.pack("<I", 1) +
            struct.pack("<I", len(name)) + name +
            struct.pack("<I", 3) + struct.pack("<I", 2) +
            struct.pack("<qq", 1, len(token_ids)) +
            struct.pack("<Q", len(payload)) + payload)


def _local_object(value, field, required=(), optional=()):
    if not isinstance(value, dict):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_FIELDS_INVALID: " + field)
    allowed = set(required) | set(optional)
    if set(value) - allowed or set(required) - set(value):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_FIELDS_INVALID: " + field)
    return value


def qwen_transfer_profiles(catalog, source, input_payload, token_count):
    """Project source tensor facts for the exact layouts supplied by the adapter."""
    from native_qwen_transfer_profile import initial_transfer_profile

    split = catalog["splitter"]
    combined = None
    for index, layout in enumerate(split.get("layouts", [split])):
        if len(layout["roles"]) < 2 or any(d > 1 for d in layout["tensor_degrees"]):
            continue  # Tensor-parallel steps carry their own slot contracts.
        profile = initial_transfer_profile(
            source, catalog["source"]["digest"], catalog["node_mapping"],
            [{"role": role} for role in layout["roles"]], layout["layer_ranges"],
            input_payload, token_count, include_decode=True)
        for collection in (profile, profile["shape_template"]):
            for row in collection["dependencies"]:
                row["layout_index"] = index
        if combined is None:
            combined = profile
        else:
            for target, rows in ((combined, profile),
                                 (combined["shape_template"], profile["shape_template"])):
                target["dependencies"].extend(rows["dependencies"])
                if len(target["dependencies"]) > 64:
                    raise ValueError("DEPLOYMENT_REQUEST_TRANSFER_PROFILE_LIMIT")
    return [combined] if combined is not None else []
def expanded_layout_roles(roles, degrees, message):
    """Expand one declared layout into its deployment role names."""
    if (not isinstance(roles, list) or not roles or
            any(not isinstance(role, str) or not role for role in roles) or
            len(roles) != len(set(roles)) or not isinstance(degrees, list) or
            len(degrees) != len(roles) or
            any(type(degree) is not int or not 1 <= degree <= 1024 for degree in degrees)):
        raise ValueError(message)
    if any(degree > 1 for degree in degrees):
        return [f"{role}/Tensor/Rank/{rank}"
                for role, degree in zip(roles, degrees) for rank in range(degree)]
    return list(roles)


ADAPTIVE_LAYER_RESOURCE_KEYS = frozenset({
    "layers", "hidden", "vocab", "weight_bytes", "embedding_bytes",
    "kv_bytes_per_token", "kv_bytes_at_ref_context", "ref_context_tokens",
    "activation_bytes", "workspace_bytes", "transient_bytes"})
ADAPTIVE_LAYER_RESOURCE_REQUIRED = (
    "layers", "hidden", "vocab", "weight_bytes", "embedding_bytes",
    "activation_bytes", "workspace_bytes", "transient_bytes")


def adaptive_splitter_requested(split):
    """Validate and return whether a catalog requests the Spec 295 adaptive splitter."""
    if not isinstance(split, dict):
        return False
    if "adaptive" in split and type(split["adaptive"]) is not bool:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: adaptive")
    if split.get("adaptive") is not True:
        return False
    # The native adaptive splitter derives candidate layouts from a whole-model
    # Qwen source catalog; it does not consume pre-enumerated splitter layouts.
    ranges = split.get("layer_ranges")
    if ("layouts" in split or split.get("kind") != "QWEN" or
            not isinstance(split.get("roles"), list) or len(split["roles"]) != 1 or
            not isinstance(split["roles"][0], str) or not split["roles"][0] or
            split.get("tensor_degrees") != [1] or
            not isinstance(ranges, list) or len(ranges) != 1 or
            not isinstance(ranges[0], list) or len(ranges[0]) != 2 or
            type(ranges[0][0]) is not int or type(ranges[0][1]) is not int or
            ranges[0][0] != 0 or ranges[0][1] <= 0):
        raise ValueError(
            "DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: adaptive requires a whole-model Qwen catalog")
    profile = split.get("layer_resource_profile")
    if profile is None:
        raise ValueError(
            "DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: adaptive requires layer_resource_profile")
    if (not isinstance(profile, dict) or
            profile.keys() - ADAPTIVE_LAYER_RESOURCE_KEYS or
            any(field not in profile for field in ADAPTIVE_LAYER_RESOURCE_REQUIRED)):
        raise ValueError(
            "DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: layer_resource_profile")
    for field, value in profile.items():
        if type(value) is not int or value < 0:
            raise ValueError(
                "DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: layer_resource_profile")
    if profile["layers"] <= 0 or (
            "ref_context_tokens" in profile and profile["ref_context_tokens"] <= 0):
        raise ValueError(
            "DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: layer_resource_profile")
    if "kv_bytes_per_token" not in profile and not (
            "kv_bytes_at_ref_context" in profile and "ref_context_tokens" in profile):
        raise ValueError(
            "DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: layer_resource_profile KV")
    return True


def load_local_profile(path):
    """Load explicit model inputs, independently of the allocation.

    The profile declares the committed model inputs, Provider roster and frozen
    token/generation fixture. Fixed profiles also declare the role mapping.
    """
    path, profile, recipe, catalog, options = load_explicit_inputs(
        path, LOCAL_PROFILE_SCHEMA)
    budgets = profile["budgets"]
    for field in LOCAL_BUDGET_FIELDS:
        if type(budgets.get(field)) is not int or budgets[field] <= 0:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_BUDGET_INVALID: " + field)
    if "queueWaitBoundMsPerItem" in budgets and (
            type(budgets["queueWaitBoundMsPerItem"]) is not int or
            budgets["queueWaitBoundMsPerItem"] < 0):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_BUDGET_INVALID: queueWaitBoundMsPerItem")
    split = catalog.get("splitter")
    if not isinstance(split, dict):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID")
    grouped_layouts = "layouts" in split
    if grouped_layouts or split.get("kind") == "QWEN" and "tensor_degrees" in split:
        roles = declared_qwen_layout_roles(split, single=not grouped_layouts)
    else:
        roles = split.get("roles")
        if (not isinstance(roles, list) or not 1 <= len(roles) <= 2 or
                any(not isinstance(role, str) or not role for role in roles) or
                len(set(roles)) != len(roles)):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID")
        if split.get("kind") == "QWEN" and "tensor_degrees" in split:
            roles = expanded_layout_roles(
                roles, split["tensor_degrees"],
                "DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: tensor degrees")
    ranked = "rank_source" in catalog
    if ranked:
        rank_source = catalog["rank_source"]
        mode = rank_source.get("parallel_layout") if isinstance(rank_source, dict) else None
        if (profile["model"].get("family") != "deepseek" or mode not in ("tp", "ep", "tp-ep") or
                len(roles) != (2 if mode == "tp-ep" else 1)):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID: rank source")
        # These are provisioned role names. The C++ catalog verifies the physical graph and
        # derives the candidate that can actually execute on the declared Providers.
        roles = [f"{stage}/Tensor/Rank/{rank}" for stage in roles for rank in range(2)]
    model = profile["model"]
    for field in ("name", "family"):
        if not isinstance(model.get(field), str) or not model[field]:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_MODEL_FIELD_INVALID: " + field)
    if not isinstance(profile.get("canonicalGraphIdentity"), str) or re.fullmatch(
            r"sha256:[0-9a-f]{64}", profile["canonicalGraphIdentity"]) is None:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GRAPH_IDENTITY_INVALID")
    identities = _local_object(profile.get("requestIdentities"),
                               "requestIdentities",
                               ("taskDescriptor", "adapterComposition", "inputLayout"))
    for field, value in identities.items():
        if not isinstance(value, str) or re.fullmatch(r"sha256:[0-9a-f]{64}", value) is None:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_REQUEST_IDENTITY_INVALID: " + field)
    if "tokenizer" not in recipe["files"]:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TOKENIZER_ASSET_REQUIRED")

    platform = profile.get("platform", {"kind": "host"})
    if isinstance(platform, str):
        platform = {"kind": platform}
    platform = _local_object(platform, "platform", ("kind",),
                             ("topology", "default_node", "actor_nodes", "egress",
                              "forwarder", "mtu"))
    kind = platform["kind"]
    if kind not in LOCAL_PLATFORMS:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLATFORM_INVALID")
    if "egress" in platform and kind != "minindn":
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLATFORM_INVALID: egress requires minindn")
    if "forwarder" in platform and (kind != "minindn" or platform["forwarder"] != "fast"):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLATFORM_INVALID: forwarder must be 'fast' on minindn")
    if "mtu" in platform and (kind != "minindn" or type(platform["mtu"]) is not int or
                              not 68 <= platform["mtu"] <= 65535):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLATFORM_INVALID: mtu must be 68..65535 on minindn")
    topology_source = None
    topology_hosts = None
    if kind == "minindn":
        if "topology" not in platform:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TOPOLOGY_REQUIRED")
        try:
            topology_source = verify_file(path.parent, platform["topology"])
        except (ValueError, OSError) as error:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TOPOLOGY_INVALID: " + str(error)) from error
        config = configparser.ConfigParser(delimiters=" ", allow_no_value=True)
        config.optionxform = str
        try:
            config.read(topology_source)
            topology_hosts = [row.split(":", 1)[0].strip()
                              for row in config.options("nodes")]
        except (configparser.Error, KeyError, UnicodeError) as error:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TOPOLOGY_INVALID: " + str(error)) from error
        if not topology_hosts or len(set(topology_hosts)) != len(topology_hosts):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TOPOLOGY_INVALID")

    placement_mode = profile.get("placementMode", "fixed")
    if placement_mode not in ("fixed", "dynamic"):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLACEMENT_MODE_INVALID")
    dynamic = placement_mode == "dynamic"
    placement_options = {}
    adaptive_catalog = adaptive_splitter_requested(split)
    if "adaptive" in profile:
        if type(profile["adaptive"]) is not bool:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_ADAPTIVE_INVALID")
        if profile["adaptive"] and not adaptive_catalog:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_ADAPTIVE_INVALID: catalog is not adaptive")
    adaptive = (adaptive_catalog or profile.get("adaptive") is True or
                profile.get("placementScoreMode") == "request-cost-v2")
    if adaptive and not dynamic:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_ADAPTIVE_INVALID: requires dynamic placement")
    if "expectedTurns" in profile:
        turns_hint = profile["expectedTurns"]
        if type(turns_hint) is not int or turns_hint <= 0:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_EXPECTED_TURNS_INVALID")
        placement_options["expected_turns"] = turns_hint
    if "maxPolicyMs" in profile:
        policy_ms = profile["maxPolicyMs"]
        if type(policy_ms) is not int or policy_ms <= 0:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_MAX_POLICY_INVALID")
        if policy_ms > (2000 if adaptive else 60000):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_MAX_POLICY_INVALID")
        placement_options["max_policy_ms"] = policy_ms
    elif adaptive:
        # Adaptive joint search must stay bounded; a legacy 60s default would
        # defeat the contract's max_policy_ms <= 2000 bound.
        placement_options["max_policy_ms"] = 2000
    if dynamic:
        max_candidates = profile.get("maxCandidates")
        if max_candidates is not None:
            if type(max_candidates) is not int or not 2 <= max_candidates <= 16:
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_MAX_CANDIDATES_INVALID")
        elif adaptive_catalog:
            max_candidates = 8
        elif grouped_layouts:
            max_candidates = len(split["layouts"])
        else:
            max_candidates = 2
        placement_options.update(placement_strategy="native-observation-aware-v4",
                                 max_candidates=max_candidates)
    elif "maxCandidates" in profile:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLACEMENT_MODE_INVALID: maxCandidates")
    if "requireResourceEvidence" in profile:
        if type(profile["requireResourceEvidence"]) is not bool:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_RESOURCE_EVIDENCE_INVALID")
        placement_options["require_resource_evidence"] = profile["requireResourceEvidence"]
    if "probeRefresh" in profile:
        refresh = profile["probeRefresh"]
        if kind != "minindn" or refresh not in ("off", "periodic", "short-period", "paired-short"):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROBE_REFRESH_INVALID")
        placement_options["probe_refresh"] = refresh
    if "placementScoreMode" in profile:
        score_mode = profile["placementScoreMode"]
        if not dynamic or score_mode not in ("preparation-and-network", "network-only",
                                              "request-cost", "request-cost-v2",
                                              "learned-cost", "linear-rank"):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLACEMENT_SCORE_MODE_INVALID")
        placement_options["placement_score_mode"] = score_mode
        if score_mode in ("request-cost", "request-cost-v2", "learned-cost",
                          "linear-rank") or (
                score_mode == "preparation-and-network" and
                profile.get("placementAdvisor", "off") != "off"):
            row = profile.get("placementCalibration")
            if (not isinstance(row, dict) or kind != "minindn" or
                    profile.get("requireResourceEvidence") is not True):
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_CALIBRATION_REQUIRED")
            source = verify_file(path.parent, row)
            if not 0 < row["bytes"] <= 1024 * 1024:
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_CALIBRATION_SIZE")
            placement_options["placement_calibration"] = {
                "path": str(source), "sha256": "sha256:" + row["sha256"]}
    if "sampling" in profile:
        sampling = profile["sampling"]
        if (not adaptive_catalog or not isinstance(sampling, dict) or
                sampling.get("mode") not in ("RANDOM_FEASIBLE", "FIXED_CONTROL") or
                profile.get("placementAdvisor", "off") != "off" or
                not placement_options.get("require_resource_evidence") or
                any(key in profile for key in ("automatic", "candidates"))):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_SAMPLING_INVALID")
        placement_options["sampling"] = sampling
    advisor = profile.get("placementAdvisor", "off")
    if advisor != "off":
        if (advisor not in ("shadow", "online") or not dynamic or kind != "minindn" or
                profile.get("placementScoreMode") not in (
                    "request-cost", "request-cost-v2", "preparation-and-network") or
                (not adaptive and (not grouped_layouts or len(split["layouts"]) < 2)) or
                any(p.get("gpu_devices") for p in profile["providers"])):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_ADVISOR_INVALID")
        placement_options["placement_advisor"] = advisor
    if profile.get("placementScoreMode") in ("learned-cost", "linear-rank"):
        row = profile.get("placementWeights")
        shadow = profile.get("placementShadow", True)
        if (not isinstance(row, dict) or type(shadow) is not bool or
                type(row.get("bytes")) is not int or not 0 < row["bytes"] <= 65536):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_WEIGHTS_INVALID")
        source = verify_file(path.parent, row)
        placement_options["placement_weights"] = {
            "path": str(source), "sha256": "sha256:" + row["sha256"], "shadow": shadow}
    elif "placementWeights" in profile or "placementShadow" in profile:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_WEIGHTS_UNUSED")
    provider_rows = profile.get("providers")
    if not isinstance(provider_rows, list) or not provider_rows:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDERS_INVALID")
    allow_sharing = profile.get("allowSharing", False)
    if type(allow_sharing) is not bool:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_SHARING_INVALID")
    provider_nodes, provider_devices, provider_resources, claimed = [], {}, {}, {}
    for index, row in enumerate(provider_rows):
        actor = "provider-" + str(index)
        row = _local_object(row, "providers", ("resources" if dynamic else "roles",),
                            ("node", "gpu_devices") if dynamic else ("node", "gpu_devices", "resources"))
        if "resources" in row:
            resource_limits = _local_object(
                row["resources"], "providers.resources",
                ("cpus", "limit-memory-mib", "limit-disk-mib", "limit-nic-mbps", "disk-media"),
                ("limit-cpu-millicores", "nic-interface", "admission-lease-ttl-ms",
                 "onnx-cpu-threads", "exact-packet-disk-mib", "workers"))
            # The native Provider clamps execution leases to at least one second.
            # A requester timeout must never silently extend Provider authority.
            if "admission-lease-ttl-ms" in resource_limits:
                lease = resource_limits["admission-lease-ttl-ms"]
                if type(lease) is not int or not 1000 <= lease <= min(
                        budgets["requestTimeoutMs"], 3600000):
                    raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDER_LEASE_INVALID: " + actor)
            cpus = resource_limits["cpus"]
            if (any(type(value) is not int or value <= 0
                    for field, value in resource_limits.items()
                    if field not in ("disk-media", "nic-interface")) or
                    resource_limits["disk-media"] not in ("ssd", "nvme", "hdd", "network", "memory") or
                    resource_limits.get("limit-cpu-millicores", cpus * 1000) > cpus * 1000):
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDER_RESOURCE_INVALID: " + actor)
            if resource_limits.get("exact-packet-disk-mib", 0) > min(
                    131072, resource_limits["limit-disk-mib"]):
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDER_RESOURCE_INVALID: " + actor)
            if "onnx-cpu-threads" in resource_limits:
                budget = resource_limits.get("limit-cpu-millicores", cpus * 1000)
                if resource_limits["onnx-cpu-threads"] > min(4096, budget // 1000):
                    raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDER_RESOURCE_INVALID: " + actor)
            if "nic-interface" in resource_limits:
                interface = resource_limits["nic-interface"]
                if (not isinstance(interface, str) or interface in (".", "..") or
                        not re.fullmatch(r"[A-Za-z0-9_.-]{1,15}", interface)):
                    raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDER_RESOURCE_INVALID: " + actor)
            provider_resources[actor] = dict(resource_limits)
            provider_resources[actor].setdefault("limit-cpu-millicores", cpus * 1000)
        if not dynamic:
            row_roles = row["roles"]
            if (not isinstance(row_roles, list) or
                    (not row_roles and "resources" not in row) or
                    any(not isinstance(role, str) or not role for role in row_roles)):
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDERS_INVALID")
        node = row.get("node", "local" if kind == "host" else None)
        if not isinstance(node, str) or not node:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDERS_INVALID: node")
        devices = row.get("gpu_devices", [])
        if (not isinstance(devices, list) or
                any(not isinstance(device, str) or not device for device in devices) or
                len(set(devices)) != len(devices)):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_DEVICES_INVALID")
        for device in devices:
            if device.startswith("allocated:"):
                raise ValueError(
                    "DEPLOYMENT_LOCAL_PROFILE_DEVICES_INVALID: allocation-relative device "
                    "requires Slurm placement")
            if (node, device) in claimed and not allow_sharing:
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_DEVICE_REUSED: " + device)
            claimed[node, device] = None
        provider_nodes.append(node)
        provider_devices[actor] = devices
    if not dynamic:
        covered = [role for row in provider_rows for role in row["roles"]]
        if sorted(covered) != sorted(roles):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_ROLE_MAP_INVALID")
        if ranked and any(len(row["roles"]) > 1 for row in provider_rows):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDERS_INVALID: one Provider per rank")
    if kind == "host" and len(set(provider_nodes)) != 1:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLATFORM_INVALID: host requires one node")

    declared = profile.get("nodes")
    node_rows = {}
    if declared is not None:
        if not isinstance(declared, list) or not declared:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_NODES_INVALID")
        for row in declared:
            row = _local_object(row, "nodes", ("id",), ("host", "cpus", "gpu_devices"))
            node_id = row["id"]
            if not isinstance(node_id, str) or not node_id or node_id in node_rows:
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_NODES_INVALID")
            cpus = row.get("cpus", 6)
            devices = row.get("gpu_devices", [])
            if type(cpus) is not int or cpus <= 0 or not isinstance(devices, list) or (
                    any(not isinstance(device, str) or not device for device in devices) or
                    len(set(devices)) != len(devices)):
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_NODES_INVALID")
            node_rows[node_id] = dict(id=node_id, host=row.get("host", node_id),
                                      cpus=cpus, gpu_devices=devices)
        missing = set(provider_nodes) - set(node_rows)
        if missing:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_NODES_INVALID: undeclared provider node")
    else:
        for node in dict.fromkeys(provider_nodes):
            node_rows[node] = dict(id=node, host=node, cpus=6,
                                   gpu_devices=[device for owner, device in claimed
                                                if owner == node])
    for node_id, row in node_rows.items():
        if kind == "host":
            if len(node_rows) != 1 or node_id != "local" or row["host"] != "local":
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLATFORM_INVALID: host node")
        elif row["host"] not in topology_hosts:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TOPOLOGY_INVALID: undeclared host")
        for device in row["gpu_devices"]:
            if device.startswith("allocated:"):
                raise ValueError(
                    "DEPLOYMENT_LOCAL_PROFILE_DEVICES_INVALID: allocation-relative device "
                    "requires Slurm placement")
        for device in (device for owner, device in claimed if owner == node_id):
            if device not in row["gpu_devices"]:
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_DEVICES_INVALID: undeclared device")
    default_node = platform.get("default_node", provider_nodes[0])
    if default_node not in node_rows:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLATFORM_INVALID: default node")
    # Optional per-control-actor placement; absent keeps the one default node.
    # Providers are placed by their own rows and cannot be named here.
    actor_nodes = platform.get("actor_nodes", {})
    if (not isinstance(actor_nodes, dict) or
            any(not isinstance(actor, str) or actor not in
                ("controller", "authority", "requester", "repo") or
                not isinstance(node, str) or node not in node_rows
                for actor, node in actor_nodes.items())):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_ACTOR_NODES_INVALID")
    planner_kind = profile.get("plannerKind", "onnx-dag")
    if not isinstance(planner_kind, str) or not planner_kind:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PLANNER_INVALID")

    fixture = _local_object(profile.get("fixture"), "fixture", ("turns",),
                            ("tensor_name", "expected_committed_prefix"))
    raw_turns = fixture["turns"]
    final_only = options.get("outputMode") == "FULL"
    if final_only:
        if (not isinstance(raw_turns, list) or not 1 <= len(raw_turns) <= 1024 or
                "expected_committed_prefix" in fixture):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_REQUIRES_INDEPENDENT_TURNS")
    elif not isinstance(raw_turns, list) or len(raw_turns) != 2:
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_REQUIRES_TWO_FROZEN_TURNS")
    tensor_name = fixture.get("tensor_name", "input_ids")
    if (not isinstance(tensor_name, str) or not tensor_name or len(tensor_name) > 1024 or
            not tensor_name.isascii()):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TENSOR_NAME_INVALID")
    native_tokenizer_digest = "sha256:" + recipe["files"]["tokenizer"]["sha256"]
    turns, generation_ids = [], []
    for raw in raw_turns:
        raw = _local_object(raw, "fixture.turns", ("input_tokens",), ("generation",))
        tokens = raw["input_tokens"]
        if (not isinstance(tokens, list) or not tokens or len(tokens) > MAX_FROZEN_TOKENS or
                any(type(token) is not int or token < 0 or token >= 2 ** 63 for token in tokens)):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TOKENS_INVALID")
        generation = dict(options)
        raw_generation = raw.get("generation", {})
        if not isinstance(raw_generation, dict):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GENERATION_INVALID")
        generation.update(raw_generation)
        if generation.get("useCache") is not True:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GENERATION_INVALID: useCache")
        if generation.get("outputMode") != ("FULL" if final_only else "TOKEN_STREAMING"):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GENERATION_INVALID: outputMode")
        max_new = generation.get("maxNewTokens")
        if type(max_new) is not int or max_new <= 0:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GENERATION_INVALID: maxNewTokens")
        camel = generation.get("generationId")
        snake = generation.get("generation_id")
        generation.pop("generation_id", None)
        if camel is not None and snake is not None and camel != snake:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GENERATION_INVALID: generationId")
        generation_id = camel if camel is not None else snake
        if generation_id is not None:
            if (not isinstance(generation_id, str) or
                    re.fullmatch(r"[0-9a-f]{32}", generation_id) is None or
                    (final_only and generation_id == "0" * 32)):
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GENERATION_INVALID: generationId")
            generation["generationId"] = generation_id
        declared_digest = generation.get("tokenizerDigest")
        if declared_digest is not None and declared_digest != native_tokenizer_digest:
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_TOKENIZER_DIGEST_MISMATCH")
        generation["tokenizerDigest"] = native_tokenizer_digest
        turns.append(dict(input_tokens=tokens, generation=generation,
                          generation_id=generation_id, max_new_tokens=max_new))
        generation_ids.append(generation_id)
    if any(value is not None for value in generation_ids) and not all(
            value is not None for value in generation_ids):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GENERATION_INVALID: generationId")
    declared_ids = [value for value in generation_ids if value is not None]
    if len(set(declared_ids)) != len(declared_ids):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_GENERATION_IDS_NOT_DISTINCT")
    expected = fixture.get("expected_committed_prefix")
    if expected is not None and (
            not isinstance(expected, list) or len(expected) != 2 or
            any(type(value) is not int or value <= 0 for value in expected)):
        raise ValueError("DEPLOYMENT_LOCAL_PROFILE_EXPECTED_PREFIX_INVALID")
    # Optional per-Provider bounded capture declaration.  The wire form is the
    # exact deployment parameter set validated by the Ops configuration owner;
    # the profile keeps the output names as a list so a fixture cannot smuggle
    # an unparsed comma string.
    capture_rows = profile.get("providerCapture")
    provider_capture = {}
    if capture_rows is not None:
        if (not isinstance(capture_rows, dict) or not capture_rows or
                set(capture_rows) - {"provider-" + str(index)
                                      for index in range(len(provider_rows))}):
            raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDER_CAPTURE_INVALID")
        for provider_id, row in capture_rows.items():
            label = "providerCapture." + provider_id
            row = _local_object(row, label, ("capture-complete-kv-state",),
                                ("capture-logits-output", "sample-kv-state-values",
                                 "capture-max-request-bytes"))
            complete = row["capture-complete-kv-state"]
            if type(complete) is not bool:
                raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDER_CAPTURE_INVALID: " + label)
            values = {"capture-complete-kv-state": complete}
            if "capture-logits-output" in row:
                names = row["capture-logits-output"]
                if (not isinstance(names, list) or not 1 <= len(names) <= 64 or
                        any(not isinstance(name, str) or not name or
                            len(name.encode()) > 1024 or not name.isascii()
                            for name in names) or len(set(names)) != len(names)):
                    raise ValueError(
                        "DEPLOYMENT_LOCAL_PROFILE_PROVIDER_CAPTURE_INVALID: " + label)
                values["capture-logits-output"] = ",".join(names)
            if "capture-max-request-bytes" in row:
                ceiling = row["capture-max-request-bytes"]
                if type(ceiling) is not int or not 0 < ceiling <= 4 * 1024 ** 3:
                    raise ValueError(
                        "DEPLOYMENT_LOCAL_PROFILE_PROVIDER_CAPTURE_INVALID: " + label)
                values["capture-max-request-bytes"] = ceiling
            if "sample-kv-state-values" in row:
                if (row["sample-kv-state-values"] is not True or complete or not final_only or
                        values.get("capture-logits-output") != "logits" or
                        "capture-max-request-bytes" in row):
                    raise ValueError("DEPLOYMENT_LOCAL_PROFILE_PROVIDER_CAPTURE_INVALID: " + label)
                values["sample-kv-state-values"] = True
            elif any(key != "capture-complete-kv-state" for key in values) and not complete:
                raise ValueError(
                    "DEPLOYMENT_LOCAL_PROFILE_PROVIDER_CAPTURE_INVALID: " + label +
                    " requires capture-complete-kv-state")
            provider_capture[provider_id] = values
    projection = dict(
        platform=kind, topology_source=topology_source, placement_mode=placement_mode,
        egress=platform.get("egress"),
        forwarder=platform.get("forwarder"),
        mtu=platform.get("mtu"),
        placement_options=placement_options,
        providerCapture=provider_capture,
        node_order=list(node_rows),
        nodes=[node_rows[node_id] for node_id in node_rows],
        provider_nodes=provider_nodes,
        stage_providers=[] if dynamic else [next(index for index, row in enumerate(provider_rows)
                                                 if role in row["roles"]) for role in roles],
        provider_resources=provider_resources,
        provider_devices=provider_devices, allow_sharing=allow_sharing,
        actor_nodes=dict(actor_nodes),
        default_node=default_node, plannerKind=planner_kind,
        turns=turns, expected_committed_prefix=expected, final_only=final_only)
    return profile, recipe, catalog, options, roles, projection


def _validated_provider_devices(rows, provider_count):
    if (not isinstance(rows, list) or len(rows) != provider_count or
            any(not isinstance(devices, list) or
                any(not isinstance(device, str) or not device for device in devices) or
                len(set(devices)) != len(devices) for devices in rows)):
        raise ValueError("DEPLOYMENT_PROFILE_PROVIDER_DEVICES_INVALID")
    return [list(devices) for devices in rows]


def _node_gpu_devices(name, provider_nodes, provider_devices):
    return sorted({device for node, devices in zip(provider_nodes, provider_devices)
                   if node == name for device in devices})


def apply_pipeline_layout(catalog, layout, graph_row, weight_row, generation_options):
    split = catalog["splitter"]
    base_role = split["roles"][0]
    ranges = layout["layerRanges"]
    # The native Qwen planning graph includes the layer ranges in its identity.
    # Keep the reviewed digest with those ranges; the native catalog verifies it.
    catalog["model"]["graph_digest"] = layout["planningGraphDigest"]
    roles = [base_role.rsplit("/", 1)[0] + "/" + str(index) for index in range(len(ranges))]
    resource_ceiling = split["resources_by_role"][base_role]
    # These identities name a source-bound role, not the assembled ONNX bytes.
    # The native preparer admits the graph and actual initializer digests.
    # A layout may raise individual stages above degree one. Absent the field every stage
    # stays single-rank, so the existing pipeline profiles are unchanged.
    degrees = layout.get("tensorDegrees")
    if degrees is None:
        degrees = [1] * len(roles)
    if (not isinstance(degrees, list) or len(degrees) != len(roles) or
            any(type(degree) is not int or not 1 <= degree <= 1024 for degree in degrees)):
        raise ValueError("DEPLOYMENT_PROFILE_TENSOR_DEGREES_INVALID")
    stage_inputs = [[graph_row["sha256"], weight_row["sha256"],
                     catalog["recipe"]["artifact_profile_digest"], layer_range]
                    for layer_range in ranges]
    artifacts = {role: digest(json.dumps(parts, separators=(",", ":")).encode())
                 for role, parts in zip(roles, stage_inputs)}
    split.update(roles=roles, layer_ranges=ranges, tensor_degrees=degrees,
                 artifact_digests_by_role=artifacts,
                 weight_bytes_by_role=dict.fromkeys(roles, weight_row["bytes"]),
                 resources_by_role=dict.fromkeys(roles, resource_ceiling),
                 input_ingress_role=roles[0], result_egress_role=roles[-1])
    split.pop("rank_artifact_digests_by_role", None)
    if any(degree > 1 for degree in degrees):
        # The degree changes which slice a given rank owns.
        split["rank_artifact_digests_by_role"] = {
            role: [digest(json.dumps(parts + [degree, rank], separators=(",", ":")).encode())
                   for rank in range(degree)]
            for role, parts, degree in zip(roles, stage_inputs, degrees) if degree > 1}
    # The TP fixture's stage map describes the rank boundary. The generation
    # options carry the frozen source tensor names for all 28 layers.
    for field, source, semantic in (("state_inputs", "stateInputNames", "past"),
                                    ("state_outputs", "stateOutputNames", "present")):
        names = set(generation_options[source])
        prefix = "past_key_values" if semantic == "past" else "present"
        role_map = {}
        for role, (begin, end) in zip(roles, ranges):
            bindings = {}
            for layer in range(begin, end):
                for kind in ("key", "value"):
                    name = "{}.{}.{}".format(prefix, layer, kind)
                    if name not in names:
                        raise ValueError("DEPLOYMENT_PIPELINE_STATE_TENSOR_MISSING: " + name)
                    bindings["{}_{}.{}".format(semantic, kind, layer)] = [name]
            role_map[role] = bindings
        catalog[field] = role_map
    if any(degree > 1 for degree in degrees):
        return [f"{role}/Tensor/Rank/{rank}" for role, degree in zip(roles, degrees)
                for rank in range(degree)]
    return roles


DEFAULT_SIGNING_SCHEME = "ecdsa"
ECDSA_SIGNING_KEY_ID = "ecdsa-signing"


def resolve_signing_scheme(cli_value, configured):
    """Resolve the Data/Interest signing scheme: CLI, then profile, then default."""
    scheme = cli_value or configured or DEFAULT_SIGNING_SCHEME
    if scheme not in ("rsa", "ecdsa"):
        raise ValueError("DEPLOYMENT_SIGNING_SCHEME_INVALID")
    return scheme


def prepare_ecdsa_signer(prefix, ndnsec, identity, rsa_metadata, home, inputs, env, root,
                         key_id=ECDSA_SIGNING_KEY_ID):
    """Add an EC signing key/certificate under an existing identity.

    The RSA identity key stays the default credential so NAC-ABE encryption and
    bootstrap keep their RSA requirement; the framework's split-signing path
    prefers the EC certificate for every Data/Interest signature.
    """
    signing_key = identity + "/KEY/" + key_id
    request = home / (key_id + "-request.cert")
    request.write_bytes(run(
        [ndnsec, "key-gen", "-n", "-t", "e", "--keyid", key_id, identity],
        env, root, binary=True))
    set_default = [ndnsec, "set-default", "-k"]
    run([*set_default, rsa_metadata["keyName"]], env, root)
    certificate = inputs / (home.name + "-ecdsa.cert")
    not_before = datetime.now(timezone.utc).strftime("%Y%m%d%H%M%S")
    certificate.write_bytes(run(
        [ndnsec, "cert-gen", "-s", identity, "-i", "rsa-issuer", "-S", not_before, "-r", request],
        env, root, binary=True))
    run([ndnsec, "cert-install", "-K", "-f", certificate], env, root)
    check = [prefix / "bin/ndnsf-identity-check", "--credential-metadata", home, identity]
    try:
        run([*set_default, signing_key], env, root)
        metadata = json.loads(run(check, env, root))
    finally:
        run([*set_default, rsa_metadata["keyName"]], env, root)
    if (metadata["identity"] != identity or
            metadata["keyName"] != signing_key or
            json.loads(run(check, env, root)) != rsa_metadata):
        raise ValueError("DEPLOYMENT_ECDSA_SIGNING_CERTIFICATE_MISMATCH")
    return metadata


# One Slurm allocation node carries one Provider per exclusive GPU.  The
# supported rank counts match the legal tensor degrees (1/2/4/8); any other
# count is not a supported projection.
SINGLE_NODE_PROVIDER_IDS = tuple("provider-" + str(index) for index in range(8))
SINGLE_NODE_GPU_COUNTS = (1, 2, 4, 8)
ALLOCATION_DEVICE = re.compile(r"allocated:(?:[0-9]|[1-5][0-9]|6[0-3])")
MIB = 1024 * 1024
# The bounded component needs one 80 GiB device: weight/workspace/kv/activation/
# transient peak is 63.82 GiB, so 32/48 GiB cards are not candidates.
GPU_PREFLIGHT_MIN_MEMORY_MIB = 80 * 1024
# Nominal device memory of the GRES types the Tiger partition exposes.  An
# unmapped GRES type is not assumed to be large enough.
GPU_GRES_MEMORY_MIB = {
    "h100_80gb": GPU_PREFLIGHT_MIN_MEMORY_MIB,
    "rtx_6000": 48 * 1024,
    "rtx_5000": 32 * 1024,
}
GPU_PREFLIGHT_BLOCKED_STATES = ("DRAIN", "DOWN", "INVAL", "FAIL", "UNKNOWN", "MAINT")
SCONTROL_TIMEOUT_SECONDS = 30
NVIDIA_SMI_TIMEOUT_SECONDS = 10


def single_node_slurm_placement(placement):
    """Identify the single-node Slurm projection with explicit Provider bindings."""
    return isinstance(placement, dict) and "providers" in placement


def allocation_device_index(device, gpu_count):
    """Validate one allocation-relative selector against the reservation.

    The Ops allocation owner resolves the same selector through its native GPU
    probe, so this projection never names a physical device or a visibility string.
    """
    if not isinstance(device, str) or ALLOCATION_DEVICE.fullmatch(device) is None:
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_DEVICE_INVALID")
    index = int(device[len("allocated:"):])
    if index >= gpu_count:
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_DEVICE_INVALID: exceeds reservation")
    return index


def validate_single_node_placement(placement):
    """Bind Providers to one Slurm node's allocated devices.

    The A-route bounded component runs as one Provider on one exclusive GPU;
    the two-Provider form keeps its exact device-mutual-exclusion contract; the
    4/8 rank forms are the multi-rank geometries once their catalog exists.
    An explicit MPS placement shares one RTX 5000 across bounded clients.
    The frozen two-turn token fixture belongs to the explicit local profile;
    this projection must not declare its own rendered turns.
    """
    platform, nodes, providers = placement["platform"], placement["nodes"], placement["providers"]
    count = platform.get("slurm", {}).get("gpu", {}).get("count") if isinstance(platform, dict) else None
    if (not isinstance(platform, dict) or platform.get("kind") != "slurm-apptainer" or
            type(count) is not int or count not in SINGLE_NODE_GPU_COUNTS):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID")
    if not isinstance(nodes, list) or len(nodes) != 1 or not isinstance(nodes[0], dict):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID")
    node = nodes[0]
    if (set(node) - {"id", "host", "cpus", "gpu_devices"} or
            re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]*", str(node.get("id", ""))) is None or
            not isinstance(node.get("host"), str) or not node["host"] or
            any(ord(char) < 32 for char in node["host"]) or
            type(node.get("cpus", 6)) is not int or node.get("cpus", 6) <= 0):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: node")
    slurm = platform.get("slurm")
    if not isinstance(slurm, dict) or slurm.get("nodes") != 1:
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: slurm.nodes")
    for field in ("tasksPerNode", "cpusPerTask"):
        if type(slurm.get(field)) is not int or slurm[field] <= 0:
            raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: slurm." + field)
    for field in ("partition", "account", "wallTime", "memory"):
        if not isinstance(slurm.get(field), str) or not slurm[field]:
            raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: slurm." + field)
    gpu_type = slurm.get("gpu", {}).get("type")
    if gpu_type is not None and (not isinstance(gpu_type, str) or not gpu_type):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: slurm.gpu.type")
    if node.get("cpus", 6) > slurm["tasksPerNode"] * slurm["cpusPerTask"]:
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: node.cpus")
    mps = placement.get("mps", False)
    if type(mps) is not bool or (mps and (count != 1 or gpu_type != "rtx_5000")):
        raise ValueError("DEPLOYMENT_SLURM_MPS_REQUIRES_ONE_RTX_5000")
    # Ordinary bindings reserve one device per Provider. Check roster size
    # before checking device indices so the rejection identifies the mismatch.
    allowed_count = range(2, 5) if mps else (count,)
    if not isinstance(providers, list) or len(providers) not in allowed_count:
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: provider count")
    if {row.get("id") for row in providers if isinstance(row, dict)} != set(
            SINGLE_NODE_PROVIDER_IDS[:len(providers)]):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PROVIDERS_INVALID")
    devices = node.get("gpu_devices")
    if not isinstance(devices, list) or len(set(devices)) != len(devices):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: node devices")
    for device in devices:
        allocation_device_index(device, count)
    claimed = {}
    caps = []
    shares = []
    for row in providers:
        if mps:
            if row.get("gpu_devices") == [] and set(row) == {"id", "gpu_devices"}:
                continue
            if (set(row) != {"id", "gpu_devices", "active_threads_percent", "device_memory_mib"} or
                    row.get("gpu_devices") != ["allocated:0"] or
                    type(row["active_threads_percent"]) is not int or
                    not 0 < row["active_threads_percent"] <= 100 or
                    type(row["device_memory_mib"]) is not int or row["device_memory_mib"] <= 0):
                raise ValueError("DEPLOYMENT_SLURM_MPS_PROVIDER_LIMIT_INVALID")
            caps.append(row["device_memory_mib"])
            shares.append(row["active_threads_percent"])
            continue
        if (set(row) != {"id", "gpu_devices"} or
                not isinstance(row["gpu_devices"], list) or len(row["gpu_devices"]) != 1):
            raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PROVIDERS_INVALID")
        device = row["gpu_devices"][0]
        allocation_device_index(device, count)
        if device in claimed:
            raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_DEVICE_REUSED")
        claimed[device] = row["id"]
    if mps:
        if (devices != ["allocated:0"] or len(caps) < 2 or sum(shares) > 100 or
                sum(caps) >= GPU_GRES_MEMORY_MIB[gpu_type]):
            raise ValueError("DEPLOYMENT_SLURM_MPS_DEVICE_BUDGET_INVALID")
        return
    # Every declared allocation device is owned by exactly one Provider.
    if set(devices) != set(claimed):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PLACEMENT_INVALID: node devices")


def load_two_node_placement(placement):
    """One Provider per allocation node, with the legacy frozen rendered turns."""
    platform = placement["platform"]
    nodes = placement["nodes"]
    gpu_count = platform.get("slurm", {}).get("gpu", {}).get("count")
    if (platform.get("kind") != "slurm-apptainer" or type(gpu_count) is not int or
            gpu_count not in (0, 1) or not isinstance(nodes, list) or len(nodes) != 2 or
            len({node["id"] for node in nodes}) != 2 or len({node["host"] for node in nodes}) != 2 or
            any(node.get("gpu_devices", []) != ["allocated:0"] * gpu_count for node in nodes)):
        raise ValueError("DEPLOYMENT_SLURM_TWO_NODE_PLACEMENT_INVALID")
    if "turns" in placement:
        turns = placement["turns"]
        if not isinstance(turns, list) or len(turns) != 2 or any(not isinstance(t, str) or not t for t in turns):
            raise ValueError("DEPLOYMENT_SLURM_TURNS_INVALID")
def validate_multi_gpu_placement(placement):
    """Validate a projected multi-GPU Slurm placement with provider slots."""
    platform = placement["platform"]
    nodes = placement["nodes"]
    gpu_count = platform.get("slurm", {}).get("gpu", {}).get("count")
    if (platform.get("kind") != "slurm-apptainer" or type(gpu_count) is not int or
            gpu_count not in (0, 1, 2, 3, 4) or not isinstance(nodes, list) or
            not 1 <= len(nodes) <= 8 or
            len({node["id"] for node in nodes}) != len(nodes) or
            len({node["host"] for node in nodes}) != len(nodes) or
            any(node.get("gpu_devices", []) != ["allocated:" + str(index)
                                                for index in range(gpu_count)]
                for node in nodes)):
        raise ValueError("DEPLOYMENT_SLURM_PLACEMENT_INVALID")
    if "provider_slots" in placement:
        slots = placement["provider_slots"]
        # -1 marks a CPU Provider that shares the node without claiming a GPU.
        if (not isinstance(slots, list) or not slots or
                any(not isinstance(slot, list) or len(slot) != 2 or
                    any(type(value) is not int for value in slot) or
                    not 0 <= slot[0] < len(nodes) or
                    not (slot[1] == -1 or 0 <= slot[1] < gpu_count)
                    for slot in slots)):
            raise ValueError("DEPLOYMENT_SLURM_PROVIDER_SLOTS_INVALID")
        devices = {(slot[0], slot[1]) for slot in slots if slot[1] >= 0}
        if len(devices) != len([slot for slot in slots if slot[1] >= 0]):
            raise ValueError("DEPLOYMENT_SLURM_PROVIDER_SLOT_REUSED")
    if "turns" in placement:
        turns = placement["turns"]
        if not isinstance(turns, list) or len(turns) != 2 or any(not isinstance(t, str) or not t for t in turns):
            raise ValueError("DEPLOYMENT_SLURM_TURNS_INVALID")


def load_slurm_placement(path):
    placement = read_json(path)
    if not isinstance(placement, dict):
        raise ValueError("DEPLOYMENT_SLURM_PLACEMENT_FIELDS_INVALID")
    required = {"platform", "release", "nodes", "model_input"}
    single_node = single_node_slurm_placement(placement)
    optional = {"providers", "mps"} if single_node else {"turns", "provider_slots"}
    # Slot errors are the actionable boundary when both the slot list and the
    # remaining fields are wrong; check them before the field-set comparison.
    if not single_node and "provider_slots" in placement:
        validate_multi_gpu_placement(placement)
    # Two-node placements keep their historical `turns`-only form; the
    # multi-GPU form adds `provider_slots`.  Both are subsets of the optional
    # set, but the required fields must always be present.
    keys = set(placement)
    if not required <= keys <= required | optional:
        raise ValueError("DEPLOYMENT_SLURM_PLACEMENT_FIELDS_INVALID")
    if single_node:
        validate_single_node_placement(placement)
    elif "provider_slots" not in placement:
        load_two_node_placement(placement)
    model_input = placement["model_input"]
    if model_input == {"mode": "source"} and not single_node:
        return placement
    if isinstance(model_input, dict) and set(model_input) == {"mode", "cache_root"}:
        cache_root = Path(model_input["cache_root"])
        if model_input["mode"] != "source-cache" or not cache_root.is_absolute() or not cache_root.is_dir():
            raise ValueError("DEPLOYMENT_SLURM_SOURCE_CACHE_ROOT_INVALID")
        return placement
    if (not isinstance(model_input, dict) or set(model_input) != {
            "mode", "source_directory", "source_namespace"} or model_input["mode"] != "source-cache"):
        raise ValueError("DEPLOYMENT_SLURM_SOURCE_CACHE_REQUIRED")
    cache_root = Path(model_input["source_directory"])
    if not cache_root.is_absolute() or not (cache_root / "cache-identity.json").is_file():
        raise ValueError("DEPLOYMENT_SLURM_SOURCE_CACHE_MARKER_REQUIRED")
    if re.fullmatch(r"sha256:[0-9a-f]{64}", model_input["source_namespace"]) is None:
        raise ValueError("DEPLOYMENT_SLURM_SOURCE_CACHE_NAMESPACE_INVALID")
    return placement
def slurm_provider_bindings(placement, managed):
    """Map managed Provider IDs, in roster order, to nodes and devices."""
    nodes = placement["nodes"]
    slots = placement.get("provider_slots")
    if slots is not None:
        if not managed or len(managed) != len(slots):
            raise ValueError("DEPLOYMENT_SLURM_PROVIDER_SLOT_COUNT_MISMATCH")
        return {
            actor: (nodes[slot[0]],
                    [] if slot[1] < 0 else [nodes[slot[0]]["gpu_devices"][slot[1]]])
            for actor, slot in zip(managed, slots)}
    if not managed or len(managed) != len(nodes):
        raise ValueError("DEPLOYMENT_SLURM_PROVIDER_NODE_COUNT_MISMATCH")
    return {actor: (node, node.get("gpu_devices", [])) for actor, node in zip(managed, nodes)}


def apply_slurm_placement(config, placement):
    """Place the prepared Providers on the allocation nodes.

    Without provider_slots each Provider gets its own node (one GPU each).
    provider_slots maps every allocation-owned Provider, in order, to (node index, GPU index),
    which lets one node host the two ranks of a tensor-parallel segment on two
    different GPUs while the pipeline handoff still crosses physical nodes.
    """
    config.update(platform=placement["platform"], release=placement["release"], nodes=placement["nodes"])
    nodes = config["nodes"]
    providers = [actor for actor in config["actors"] if actor["kind"] == "provider"]
    external_ids = placement.get("external_providers", [])
    if (not isinstance(external_ids, list) or len(external_ids) > 1 or
            any(not isinstance(actor, str) for actor in external_ids)):
        raise ValueError("DEPLOYMENT_SLURM_EXTERNAL_PROVIDERS_INVALID")
    external = set(external_ids)
    if not external <= {actor["id"] for actor in providers}:
        raise ValueError("DEPLOYMENT_SLURM_EXTERNAL_PROVIDER_UNKNOWN")
    managed = [actor for actor in providers if actor["id"] not in external]
    provider_devices = slurm_provider_bindings(placement, [actor["id"] for actor in managed])
    for actor in config["actors"]:
        if actor["id"] in external or actor.get("external"):
            for field in ("node", "credential_home", "resources", "parameters", "file_keyring"):
                actor.pop(field, None)
            actor["external"] = True
            continue
        if actor["kind"] == "provider":
            node, devices = provider_devices[actor["id"]]
        else:
            node, devices = nodes[0], []
        actor["node"] = node["id"]
        actor["resources"].update(gpu_devices=devices, allow_sharing=False)
        if actor["kind"] == "provider":
            actor["parameters"]["offer-backend"] = "onnxruntime-cuda" if devices else "onnxruntime-cpu"
    group = config["network"]["group"]
    config["network"]["routes"] = [
        {"from": local["id"], "to": remote["id"], "prefix": prefix}
        for local in nodes for remote in nodes if local["id"] != remote["id"]
        for prefix in (group, *(actor["identity"] for actor in config["actors"]
                                if actor.get("node") == remote["id"]))]


def apply_slurm_multi_node_projection(local_projection, placement):
    """Bind an explicit workload and its unchanged resource limits to the allocation."""
    if placement["model_input"] != {"mode": "source"} or "turns" in placement:
        raise ValueError("DEPLOYMENT_SLURM_EXPLICIT_PROFILE_REQUIRES_REPO_SOURCE_AND_PROFILE_TURNS")
    nodes = placement["nodes"]
    bindings = slurm_provider_bindings(placement, list(local_projection["provider_devices"]))
    return dict(local_projection,
                provider_devices={actor: devices for actor, (_, devices) in bindings.items()},
                provider_nodes=[node["id"] for node, _ in bindings.values()],
                nodes=nodes, node_order=[node["id"] for node in nodes],
                default_node=nodes[0]["id"], actor_nodes={})


def apply_slurm_single_node_projection(local_projection, placement):
    """Rebind the local profile's Providers to the one Slurm allocation node.

    The selected node hosts every local actor, so the control actors keep the
    node default; the Providers keep distinct
    allocation-relative devices.  The explicit local profile must declare the
    same Provider count and IDs as the placement, and the frozen turns stay
    exactly as the local profile validated them.
    """
    if local_projection.get("placement_mode") == "dynamic" and not placement.get("mps"):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_REQUIRES_FIXED_PLACEMENT")
    node = placement["nodes"][0]
    rows = placement["providers"]
    if (len(local_projection["provider_nodes"]) != len(rows) or
            sorted(local_projection["provider_devices"]) != sorted(row["id"] for row in rows)):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PROVIDER_COUNT_MISMATCH")
    projection = dict(local_projection)
    projection["provider_devices"] = {row["id"]: list(row["gpu_devices"]) for row in rows}
    if placement.get("mps"):
        projection["allow_sharing"] = True
    projection["provider_nodes"] = [node["id"]] * len(rows)
    projection["nodes"] = [dict(id=node["id"], host=node["host"], cpus=node.get("cpus", 6),
                                gpu_devices=list(node["gpu_devices"]))]
    projection["node_order"] = [node["id"]]
    projection["default_node"] = node["id"]
    projection["actor_nodes"] = {}
    return projection


def apply_slurm_single_node_placement(config, placement):
    """Bind the prepared Providers to the devices of the single allocation node."""
    node = placement["nodes"][0]
    device_rows = {row["id"]: list(row["gpu_devices"]) for row in placement["providers"]}
    config_nodes = {row["id"]: row for row in config["nodes"]}
    if (set(config_nodes) != {node["id"]} or config_nodes[node["id"]]["host"] != node["host"] or
            config_nodes[node["id"]]["gpu_devices"] != node["gpu_devices"]):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_NODE_MISMATCH")
    providers = [actor for actor in config["actors"] if actor["kind"] == "provider"]
    if sorted(actor["id"] for actor in providers) != sorted(device_rows):
        raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_PROVIDER_COUNT_MISMATCH")
    claimed = set()
    mps = placement.get("mps", False)
    provider_rows = {row["id"]: row for row in placement["providers"]}
    for actor in config["actors"]:
        devices = device_rows.get(actor["id"], []) if actor["kind"] == "provider" else []
        if actor["kind"] == "provider":
            if not mps and claimed & set(devices):
                raise ValueError("DEPLOYMENT_SLURM_SINGLE_NODE_DEVICE_REUSED")
            claimed.update(devices)
            actor["parameters"]["offer-backend"] = (
                "onnxruntime-cuda" if devices else "onnxruntime-cpu")
        actor["node"] = node["id"]
        actor["resources"].update(gpu_devices=devices, allow_sharing=bool(mps and devices))
        if mps and devices:
            row = provider_rows[actor["id"]]
            actor["resources"]["mps_active_thread_percentage"] = row["active_threads_percent"]
            actor["parameters"]["limit-device-memory-mib"] = row["device_memory_mib"]
    config.update(platform=placement["platform"], release=placement["release"])
    # One allocation node has no inter-node route to configure.
    config["network"]["routes"] = []


def estimated_role_memory_budgets(catalog):
    """Return the native per-role GPU memory budget from the catalog.

    NativeRoleResourceRequirement::estimatedPeakGpuMemoryBytes sums the five
    declared byte fields, converts the exact integer sum to binary64, multiplies
    by the declared safety margin and truncates to an integer.  Reproduce that
    conversion (no ceiling or rounding of the native result) so the precheck
    compares the same peak the native admission owner charges a device.
    """
    splitter = catalog.get("splitter") if isinstance(catalog, dict) else None
    roles = splitter.get("roles") if isinstance(splitter, dict) else None
    profiles = splitter.get("resources_by_role") if isinstance(splitter, dict) else None
    if not isinstance(roles, list) or not roles or not isinstance(profiles, dict):
        return {}
    budgets = {}
    for role in roles:
        row = profiles.get(role)
        if not isinstance(row, dict):
            return {}
        values = []
        for field in ("weight_bytes", "workspace_bytes", "kv_bytes",
                      "activation_bytes", "transient_bytes"):
            value = row.get(field)
            if type(value) is not int or value < 0:
                return {}
            values.append(value)
        margin = row.get("safety_margin")
        if (isinstance(margin, bool) or not isinstance(margin, (int, float)) or
                not math.isfinite(margin) or margin < 1.0):
            return {}
        peak = int(sum(values) * margin)
        budgets[role] = dict(
            weightBytes=values[0], workspaceBytes=values[1], kvBytes=values[2],
            activationBytes=values[3], transientBytes=values[4],
            safetyMargin=margin, peakBytes=peak,
            peakMiB=(peak + MIB - 1) // MIB)
    return budgets


def projected_provider_memory_budgets(local_projection, roles, catalog):
    """Project each Provider's roles to one device memory peak."""
    budgets = estimated_role_memory_budgets(catalog)
    if not budgets:
        return {}
    if "rank_source" in catalog:
        # The native rank compiler copies the stage requirement to each rank.
        budgets = {f"{stage}/Tensor/Rank/{rank}": budget
                   for stage, budget in budgets.items() for rank in range(2)}
    result = {}
    for index in range(len(local_projection["provider_nodes"])):
        provider = "provider-" + str(index)
        actor_roles = [role for role, stage in
                       zip(roles, local_projection["stage_providers"]) if stage == index]
        if not actor_roles or any(role not in budgets for role in actor_roles):
            return {}
        peak = sum(budgets[role]["peakBytes"] for role in actor_roles)
        result[provider] = dict(roles=actor_roles, peakBytes=peak,
                                peakMiB=(peak + MIB - 1) // MIB,
                                roleBudgets={role: budgets[role] for role in actor_roles})
    return result


def _tres_gpu_count(tres):
    if not isinstance(tres, str):
        return 0
    match = re.search(r"(?:^|,)gres/gpu=([0-9]+)(?:,|$)", tres)
    return int(match.group(1)) if match is not None else 0


def _gres_gpu(text):
    """Return (type, count) for the first GPU GRES entry of a Slurm Gres= field."""
    if not isinstance(text, str):
        return None, 0
    for item in text.split(","):
        match = re.fullmatch(r"gpu(?::([A-Za-z0-9_.-]+))?:([0-9]+)(?:\([^)]*\))?", item.strip())
        if match is not None:
            return match.group(1), int(match.group(2))
    return None, 0


def parse_scontrol_show_node(text):
    """Parse only the read-only Slurm node fields the GPU precheck consumes."""
    nodes = []
    for block in text.split("\n\n"):
        fields = {}
        for line in block.splitlines():
            for match in re.finditer(r"([A-Za-z][A-Za-z0-9_]*)=(\S*)", line):
                fields.setdefault(match.group(1), match.group(2))
        name = fields.get("NodeName")
        if not name:
            continue
        gres_type, gres_total = _gres_gpu(fields.get("Gres", ""))
        total = gres_total or _tres_gpu_count(fields.get("CfgTRES", ""))
        allocated = min(_tres_gpu_count(fields.get("AllocTRES", "")), total)
        nodes.append(dict(node=name, host=fields.get("NodeHostName", name),
                          state=fields.get("State", ""), gresType=gres_type,
                          gpuTotal=total, gpuAllocated=allocated,
                          gpuFree=max(0, total - allocated)))
    return nodes


def parse_nvidia_smi_memory(text):
    rows = []
    for line in text.splitlines():
        fields = [value.strip() for value in line.split(",")]
        if len(fields) != 3:
            continue
        try:
            rows.append(dict(index=int(fields[0]), totalMiB=int(fields[1]),
                             freeMiB=int(fields[2])))
        except ValueError:
            continue
    return rows


def probe_local_gpu_memory():
    """Read this host's visible GPU memory, if any, without changing state."""
    tool = shutil.which("nvidia-smi")
    if tool is None:
        return None
    try:
        result = subprocess.run(
            [tool, "--query-gpu=index,memory.total,memory.free",
             "--format=csv,noheader,nounits"],
            stdin=subprocess.DEVNULL, capture_output=True, text=True,
            timeout=NVIDIA_SMI_TIMEOUT_SECONDS)
    except (OSError, subprocess.SubprocessError):
        return None
    if result.returncode:
        return None
    rows = parse_nvidia_smi_memory(result.stdout)
    return rows or None


def probe_slurm_gpu_inventory(local_gpu_probe=None):
    """Read Slurm GRES allocation and any visible local GPU memory, read-only.

    Returns None when no Slurm client is available on this host (a login or CPU
    node without the scheduler tools cannot prove a candidate window).
    """
    tool = shutil.which("scontrol")
    if tool is None:
        return None
    try:
        result = subprocess.run([tool, "show", "node"], stdin=subprocess.DEVNULL,
                                capture_output=True, text=True,
                                timeout=SCONTROL_TIMEOUT_SECONDS)
    except (OSError, subprocess.SubprocessError) as error:
        raise RuntimeError("Slurm node query failed: " + str(error)) from error
    if result.returncode:
        raise RuntimeError("Slurm node query failed with status " + str(result.returncode))
    inventory = parse_scontrol_show_node(result.stdout)
    memory = (local_gpu_probe or probe_local_gpu_memory)()
    if memory:
        hosts = {socket.gethostname(), socket.gethostname().split(".")[0]}
        for row in inventory:
            if row["node"] in hosts or row["host"] in hosts:
                # One exclusive device needs one card's total, not a sum over cards.
                row.update(memoryTotalMiB=max(gpu["totalMiB"] for gpu in memory),
                           memoryFreeMiB=max(gpu["freeMiB"] for gpu in memory),
                           memorySource="nvidia-smi")
    return inventory


def select_gpu_candidates(inventory, required_mib=None,
                          minimum_mib=GPU_PREFLIGHT_MIN_MEMORY_MIB, *,
                          count=1, host=None, gpu_type=None):
    """Select nodes that can satisfy the explicit allocation geometry."""
    candidates, rejected = [], []
    for row in inventory or []:
        name = row.get("node")
        if host is not None and host not in (name, row.get("host")):
            continue
        state = str(row.get("state") or "").upper()
        if any(marker in state for marker in GPU_PREFLIGHT_BLOCKED_STATES):
            rejected.append(dict(node=name, reason="node state " + state))
            continue
        gpu_total = row.get("gpuTotal")
        if type(gpu_total) is not int or gpu_total < 1:
            rejected.append(dict(node=name, reason="no GPU reservation"))
            continue
        gres_type = row.get("gresType")
        if gpu_type is not None and gres_type != gpu_type:
            rejected.append(dict(node=name, reason="GPU type differs from reservation"))
            continue
        memory_total = GPU_GRES_MEMORY_MIB.get(gres_type)
        memory_source = "gres-type" if memory_total is not None else None
        if memory_total is None:
            memory_total = row.get("memoryTotalMiB")
            memory_source = row.get("memorySource")
        if type(memory_total) is not int:
            rejected.append(dict(node=name, reason="device memory unknown"))
            continue
        if memory_total < minimum_mib:
            rejected.append(dict(node=name,
                                 reason="device memory below " + str(minimum_mib) + " MiB"))
            continue
        gpu_free = row.get("gpuFree")
        if type(gpu_free) is not int or gpu_free < count:
            rejected.append(dict(node=name, reason="not enough free GPUs for reservation"))
            continue
        memory_free = row.get("memoryFreeMiB")
        if type(memory_free) is not int:
            # Slurm allocates whole GPUs: an unallocated slot starts with the
            # device's nominal memory free.  A memory total read inside this
            # process's own allocation is never used to overwrite that.
            memory_free = memory_total
            memory_source = (memory_source or "device") + "-unallocated"
        if required_mib is not None and memory_free < required_mib:
            rejected.append(dict(node=name, reason="free memory below role budget"))
            continue
        candidates.append(dict(node=name, host=row.get("host", name), state=state,
                               gresType=gres_type, gpuTotal=gpu_total, gpuFree=gpu_free,
                               memoryTotalMiB=memory_total, memoryFreeMiB=memory_free,
                               memorySource=memory_source))
    return candidates, rejected


def preflight_gpu_candidates(placement, required_mib, probe=None, *,
                             minimum_mib=GPU_PREFLIGHT_MIN_MEMORY_MIB):
    """Return a read-only candidate report before any allocation is submitted."""
    gpu = placement["platform"]["slurm"]["gpu"]
    count = gpu["count"]
    report = dict(gpuCount=count, requiredMiB=required_mib,
                  minimumDeviceMiB=minimum_mib,
                  candidates=[], rejected=[])
    try:
        inventory = (probe or probe_slurm_gpu_inventory)()
    except RuntimeError as error:
        report.update(status="QUERY_FAILED", reason=str(error))
        return report
    if inventory is None:
        report.update(status="UNAVAILABLE", reason="scontrol unavailable on this host")
        return report
    node = placement["nodes"][0]
    host = node.get("host") or node["id"]
    candidates, rejected = select_gpu_candidates(
        inventory, required_mib, minimum_mib, count=count, host=host, gpu_type=gpu.get("type"))
    if not candidates:
        if not rejected:
            rejected.append(dict(node=host, reason="requested host absent from Slurm inventory"))
        report.update(status="TARGET_NODE_NOT_CANDIDATE", targetNodes=[host], rejected=rejected)
        return report
    report["targetCandidates"] = [row["node"] for row in candidates]
    report.update(status="CANDIDATE" if candidates else "NO_CANDIDATE",
                  candidates=candidates, rejected=rejected)
    return report


def slurm_single_node_projection_summary(profile, local_projection, placement, roles,
                                         catalog, gpu_report):
    """Describe the deployment fields the projection would generate, without writes."""
    node = placement["nodes"][0]
    budgets = projected_provider_memory_budgets(local_projection, roles, catalog)
    providers = []
    for row in placement["providers"]:
        index = int(row["id"].split("-")[1])
        devices = list(row["gpu_devices"])
        providers.append(dict(
            id=row["id"], node=node["id"], gpu_devices=devices,
            offerBackend="onnxruntime-cuda" if devices else "onnxruntime-cpu",
            roles=[role for role, stage in
                   zip(roles, local_projection["stage_providers"]) if stage == index],
            memoryBudget=budgets.get(row["id"])))
    return dict(
        platform=placement["platform"]["kind"],
        nodes=[dict(id=node["id"], host=node["host"], cpus=node.get("cpus", 6),
                    gpu_devices=list(node["gpu_devices"]))],
        providerCount=len(providers), providers=providers,
        artifactCacheMaxMiB=profile["budgets"].get("artifactCacheMaxMiB"),
        gpuPrecheck=gpu_report)


def prepare(profile, layout, recipe, assets, asset_manifest, prefix, root, namespace,
            install_receipt, ndnsec, openssl, env, resources, interpreter, facilities, placement=None,
            explicit_inputs=None, image_tools=False, local_projection=None, *, provider_cpus=None,
            model_cache=None, ack_timeout_ms=1000):
    dynamic = local_projection is not None and local_projection.get("placement_mode") == "dynamic"
    use_conversation = local_projection is None or bool(placement and placement.get("mps"))
    final_only = bool(local_projection and local_projection.get("final_only"))
    if final_only and use_conversation:
        raise ValueError("TOKEN_FINAL requires independent requests")
    selection_providers = local_projection.get("provider_resources", {}) if local_projection else {}
    inputs = root / "inputs"
    inputs.mkdir(mode=0o700)
    credentials = root / "credentials"
    credentials.mkdir(mode=0o700)
    operator_home = root / "operator-home"
    operator_home.mkdir(mode=0o700)
    # Native statistics sinks open their file directly; the input owner creates
    # this private parent before any actor is launched.
    (root / "statistics").mkdir(mode=0o700)
    # Deployment-owned file-protection key rings, generated beside the actor
    # credentials, owner-only, and never reused across deployments.  The
    # Controller refuses to start without the controller-abe entry that seals
    # its durable ABE generation; a Requester that publishes a stored model
    # seals that handle under the first entry of its own ring.  The deployment
    # contract requires the two secret owners to hold distinct files.
    controller_keyring = credentials / "controller-abe.keyring"
    with open(controller_keyring, "x",
              opener=lambda path, flags: os.open(path, flags, 0o600)) as stream:
        stream.write("controller-abe " + secrets.token_hex(32) + "\n")
    requester_keyring = credentials / "requester-model.keyring"
    with open(requester_keyring, "x",
              opener=lambda path, flags: os.open(path, flags, 0o600)) as stream:
        stream.write("requester-model " + secrets.token_hex(32) + "\n")
    env = dict(env, HOME=str(operator_home))
    native_prefix = Path(placement["release"]["prefix"]) if image_tools else prefix
    identity_check = native_prefix / "bin/ndnsf-identity-check"

    def native_command(argv, home, read_only=()):
        if image_tools:
            return slurm_image_command(placement, home, argv, read_only, env=env)
        return argv

    if explicit_inputs is None:
        catalog = read_json(contained_file(resources, profile["catalog"]))
        generation_options = read_json(contained_file(resources, profile["generationOptions"]))
    else:
        catalog, generation_options, explicit_roles = explicit_inputs
    graph_row, weight_row = recipe["files"]["canonicalGraph"], recipe["files"]["canonicalWeights"]
    splitter = catalog["splitter"]
    grouped_layouts = "layouts" in splitter
    base_role = explicit_roles[0] if grouped_layouts else splitter["roles"][0]
    if profile.get("tensorProjection"):
        splitter["tensor_projection"] = profile["tensorProjection"]
    if "tensorRankWeights" in profile:
        weights = profile["tensorRankWeights"]
        if splitter["roles"] != [base_role] or splitter["tensor_degrees"] != [len(weights)]:
            raise ValueError("DEPLOYMENT_TENSOR_RANK_WEIGHTS_DEGREE_MISMATCH")
        ranks = splitter["rank_artifact_digests_by_role"][base_role]
        splitter["tensor_rank_weights_by_role"] = {base_role: weights}
        splitter["rank_artifact_digests_by_role"][base_role] = [
            digest(json.dumps([artifact, weights], separators=(",", ":")).encode())
            for artifact in ranks]
    wired = explicit_inputs is None and profile["id"] in WIRED_VARIANTS
    tensor_parallel = layout is None and (not wired or profile["id"] == WIRED_TP)
    if explicit_inputs is not None:
        tensor_parallel = splitter.get("tensor_degrees") == [2]
        roles = explicit_roles
        if local_projection is not None:
            # The committed catalog supplies roles; the local profile supplies
            # the roster and any fixed mapping.
            tensor_parallel = False
            provider_nodes = local_projection["provider_nodes"]
            stage_providers = local_projection["stage_providers"]
        else:
            provider_nodes = ["control", "worker"]
            stage_providers = [profile["providerRoles"].index(role) for role in roles]
    elif wired:
        actor_nodes = dict(profile["actorNodes"])
        node_names = profile["nodes"]
        provider_count = profile["providers"]
        if tensor_parallel and provider_count == 2 and splitter["tensor_degrees"] == [2] \
                and len(splitter["roles"]) == 1:
            roles = [base_role + "/Tensor/Rank/" + str(rank) for rank in range(provider_count)]
        elif not tensor_parallel and splitter["tensor_degrees"] == [1] * provider_count \
                and len(splitter["roles"]) == provider_count:
            roles = splitter["roles"]
        else:
            raise ValueError("DEPLOYMENT_PROFILE_SPLITTER_UNSUPPORTED")
        stage_providers = range(provider_count)
        provider_nodes = [actor_nodes["provider-" + str(index)] for index in stage_providers]
        topology_resource = profile["topology"]
    elif layout is None:
        # A profile may declare its own provider set and topology; the two-rank
        # equal split stays the default so existing profiles are unchanged.
        # `tensor_degrees` must equal the rank count: the splitter divides each
        # tensor into exactly `degree` equal parts, so a 4-rank plan needs a
        # catalog whose degree is 4, not a relabelled two-rank one.
        provider_nodes = profile.get("providerNodes", ["control", "worker"])
        rank_count = len(provider_nodes)
        degrees = splitter.get("tensor_degrees")
        if degrees is not None and degrees != [rank_count]:
            raise ValueError("DEPLOYMENT_PROFILE_TENSOR_DEGREE_MISMATCH")
        roles = [base_role + "/Tensor/Rank/" + str(rank) for rank in range(rank_count)]
        stage_providers = list(range(rank_count))
        topology_resource = profile.get("topology", "fixtures/native-deployment/two-provider.conf")
    else:
        roles = apply_pipeline_layout(catalog, layout, graph_row, weight_row, generation_options)
        provider_nodes = layout["providerNodes"]
        stage_providers = layout["stageProviders"]
        topology_resource = layout["topology"]
        if (len(roles) != len(stage_providers) or
                set(stage_providers) != set(range(len(provider_nodes)))):
            raise ValueError("DEPLOYMENT_PIPELINE_ROLE_MAP_INVALID")
    # A local roster can host any admitted rank. Size the session cache for
    # the largest candidate before assigning ranks, including hybrid stages.
    tensor_layers = 0
    for candidate in splitter.get("layouts", [splitter]):
        if (tensor_parallel or profile.get("tensorProjection") or
                (splitter.get("kind") == "QWEN" and
                 any(d > 1 for d in candidate.get("tensor_degrees", [])))):
            layers = sum(end - begin for begin, end in candidate.get("layer_ranges", []))
            tensor_layers = max(tensor_layers, layers)
    adaptive_layers = 0
    if profile.get("adaptive") or splitter.get("adaptive") is True:
        layer_profile = splitter.get("layer_resource_profile")
        candidate_layers = layer_profile.get("layers", 0) if isinstance(layer_profile, dict) else 0
        if type(candidate_layers) is int and candidate_layers > 0:
            adaptive_layers = candidate_layers
    session_layers = max(tensor_layers, adaptive_layers)
    if splitter.get("kind") == "DEEPSEEK_V41":
        # The native DeepSeek adapter verifies the ONNX source and derives the
        # layout from that graph and its versioned facts.
        canonical = catalog.get("source", {}).get("canonical_graph_digest")
        if (not isinstance(canonical, str) or
                canonical != catalog["model"].get("graph_digest") or
                canonical != profile.get("canonicalGraphIdentity")):
            raise ValueError("DEPLOYMENT_CATALOG_LAYOUT_INVALID: DeepSeek source graph identity")
    elif not grouped_layouts:
        try:
            validate_catalog_layout(catalog)
        except LayoutError as error:
            raise ValueError("DEPLOYMENT_CATALOG_LAYOUT_INVALID: " + str(error)) from error
    provider_roles = {"provider-" + str(index): [] for index in range(len(provider_nodes))}
    for role, index in zip(roles, stage_providers):
        provider_roles["provider-" + str(index)].append(role)
    declared_devices = (layout.get("providerDevices") if layout is not None
                        else profile.get("providerDevices"))
    provider_devices = _validated_provider_devices(
        declared_devices if declared_devices is not None else [[] for _ in provider_nodes],
        len(provider_nodes))
    devices_by_provider = {"provider-" + str(index): provider_devices[index]
                           for index in range(len(provider_nodes))}
    names = ["controller", "authority", "requester", *provider_roles]
    # A prepared source cache is local input, not a Repo publication: no Repo
    # actor, grant or route may be generated for that mode.  A Repo source in a
    # placement still keeps the Repo actor and its service prefix.
    uses_repo_source = model_cache is None and (
        placement is None or placement["model_input"]["mode"] == "source")
    if uses_repo_source:
        names.insert(3, "repo")
    identities = {name: namespace + "/" + name for name in names}
    if local_projection is not None:
        actor_nodes = dict.fromkeys(identities, local_projection["default_node"])
        actor_nodes.update({actor: node for actor, node in
                            local_projection["actor_nodes"].items() if actor in identities})
        actor_nodes.update(zip(provider_roles, provider_nodes))
        node_names = dict.fromkeys(local_projection["node_order"])
    elif not wired:
        actor_nodes = dict.fromkeys(identities, "control")
        actor_nodes.update(zip(provider_roles, provider_nodes))
        node_names = dict.fromkeys(["control", *provider_nodes])
    if not uses_repo_source:
        # Built-in wired profiles still name the Repo node; that actor is not
        # part of a source-cache deployment.
        actor_nodes.pop("repo", None)
    if set(actor_nodes) != set(identities) or not set(actor_nodes.values()) <= set(node_names):
        raise ValueError("DEPLOYMENT_PROFILE_ACTOR_NODES_INVALID")
    network = dict(group=namespace + "/group", service=namespace + "/inference",
                   artifact_service=namespace + "/artifact-grants")
    if "repo" in identities:
        network["repo_service"] = namespace + "/repo-service"
    certificates, metadata, homes, offer_signers = {}, {}, {}, {}
    signing_scheme = profile.get("providerSigning", DEFAULT_SIGNING_SCHEME)
    if signing_scheme not in ("rsa", "ecdsa"):
        raise ValueError("DEPLOYMENT_SIGNING_SCHEME_INVALID")
    # The framework's split signing prefers an EC certificate when one exists
    # under the identity and falls back to RSA. Providers and the Requester are
    # the actors whose Data/Interest signing path implements that preference;
    # the Controller/Authority keep RSA because NAC-ABE encryption and
    # certificate bootstrap require an RSA controller/authority certificate.
    signing_actors = sorted(set(provider_roles) | ({"requester"} if "requester" in identities else set()))
    ecdsa_roles = []
    signing_fallbacks = {}
    for actor, identity in identities.items():
        home = credentials / actor
        home.mkdir(mode=0o700)
        actor_env = dict(env, HOME=str(home))
        certificates[actor] = inputs / (actor + ".cert")
        certificates[actor].write_bytes(run(
            native_command([ndnsec, "key-gen", "-t", "r", identity], home),
            actor_env, root, binary=True))
        metadata[actor] = json.loads(run(native_command([
            identity_check, "--credential-metadata", home, identity], home),
            actor_env, root))
        if metadata[actor]["identity"] != identity:
            raise ValueError("DEPLOYMENT_CREDENTIAL_IDENTITY_MISMATCH")
        homes[actor] = home
        if actor in signing_actors and signing_scheme == "ecdsa":
            try:
                signer_metadata = prepare_ecdsa_signer(
                    prefix, ndnsec, identity, metadata[actor], home, inputs, actor_env, root)
                ecdsa_roles.append(actor)
                if actor in provider_roles:
                    offer_signers[actor] = signer_metadata
            except Exception as error:  # EC unavailable: retain the RSA signer
                message = str(error)
                if ("DEPLOYMENT_ECDSA_SIGNING_CERTIFICATE_MISMATCH" in message or
                        "DEPLOYMENT_CREDENTIAL_IDENTITY_MISMATCH" in message):
                    raise
                signing_fallbacks[actor] = message.splitlines()[0][:160]
                if actor in provider_roles:
                    offer_signers[actor] = metadata[actor]
        elif actor in provider_roles:
            offer_signers[actor] = metadata[actor]
    # Peers mount each public key as an input without opening any other role's home.
    authority_key = ed25519_key(openssl, homes["authority"] / "grant",
                                inputs / "authority-grant-public.pem", env, root)
    requester_key = ed25519_key(openssl, homes["requester"] / "requester",
                                inputs / "requester-public.pem", env, root)
    content_key = homes["authority"] / "content-key.bin"
    content_key.write_bytes(secrets.token_bytes(32))
    journal_key = homes["requester"] / "conversation.key"
    if use_conversation:
        journal_key.write_bytes(secrets.token_bytes(32))
    content_key_id = "content-" + secrets.token_hex(16)
    recipients, offers, parameters = {}, {}, {}
    for actor, actor_roles in provider_roles.items():
        selection_provisioned = actor in selection_providers
        protected_model = (catalog["model"]["model_name"] if selection_provisioned
                           else profile["model"]["name"])
        recipient = ed25519_key(openssl, homes[actor] / "recipient",
                                inputs / (actor + "-recipient-public.pem"), env, root)
        offer = ed25519_key(openssl, homes[actor] / "offer",
                            inputs / (actor + "-offer-public.pem"), env, root)
        recipients[identities[actor]] = str(recipient[1])
        offers[actor] = offer
        public = homes[actor] / "public"
        public.mkdir(mode=0o700)
        hint = public / "authority-public.pem"
        shutil.copyfile(authority_key[1], hint)
        write_json(public / "trust-root-registry-v1.json", {
            "schemaVersion": 1, "status": "CONFIGURED", "artifactPolicyAuthority": {
                "publicKeyAlgorithm": "ed25519", "signatureAlgorithm": "ed25519",
                # Selection-provisioned grants carry the canonical catalog name.
                "grantSchema": "ndnsf-di-key-grant-v1", "acceptedModelFamilies": [protected_model],
                "protectionEpochs": ["epoch-1"], "publicKeyPath": "public/authority-public.pem",
                "publicKeySha256": "sha256:" + file_digest(hint),
                "authorityId": identities["authority"], "keyId": content_key_id}})
        key_map = homes[actor] / "recipient-map.json"
        write_json(key_map, {identities[actor]: str(recipient[0])})
        if local_projection is not None:
            # The local projection binds each Provider to its own node device;
            # the Ops device-mutual-exclusion check still owns admission.
            # The launcher gives each boot a fresh statistics path.
            parameters[actor] = {
                "grant-authority-public-key": str(hint), "recipient-key-map": str(key_map),
                "selection-offer-key-file": str(offer[0]),
                "offer-backend": ("onnxruntime-cuda"
                                  if local_projection["provider_devices"][actor]
                                  else "onnxruntime-cpu"),
                "offer-can-provision": True, "allow-selection-generation-options": True,
                "permission-wait-ms": profile["budgets"]["permissionWaitMs"],
                "assembly-timeout-ms": profile["budgets"]["requestTimeoutMs"],
                "repo-fetch-timeout-ms": profile["budgets"]["requestTimeoutMs"],
                "conversation-retention-ms": profile["budgets"]["conversationRetentionMs"]}
            if selection_provisioned:
                parameters[actor]["selection-provisioned"] = True
                parameters[actor].update(
                    (key, value) for key, value in selection_providers[actor].items()
                    if key != "cpus")
            else:
                parameters[actor]["roles"] = ",".join(actor_roles)
            # A qualification local profile declares the bounded capture the
            # independent tensor oracle reads; the deployment config owner still
            # validates every value above.
            parameters[actor].update(
                local_projection.get("providerCapture", {}).get(actor, {}))
        else:
            parameters[actor] = {
                "grant-authority-public-key": str(hint), "recipient-key-map": str(key_map),
            "selection-offer-key-file": str(offer[0]),
            "offer-backend": ("onnxruntime-cuda" if devices_by_provider.get(actor)
                              else profile["backend"]),
            "offer-can-provision": True, "allow-selection-generation-options": True,
            "permission-wait-ms": profile["budgets"]["permissionWaitMs"],
            "assembly-timeout-ms": profile["budgets"]["requestTimeoutMs"],
            "repo-fetch-timeout-ms": profile["budgets"]["requestTimeoutMs"],
            "conversation-retention-ms": profile["budgets"]["conversationRetentionMs"],
            "roles": ",".join(actor_roles)}
        if "artifactCacheMaxMiB" in profile["budgets"]:
            parameters[actor]["artifact-cache-max-mib"] = profile["budgets"]["artifactCacheMaxMiB"]
        # Explicit opt-in load estimate for roles that are assembled but not
        # loaded. Absent from the budgets, the Provider keeps the load cost
        # unknown and the requester keeps falling back.
        if "loadEstimateMsPerMiB" in profile["budgets"]:
            parameters[actor]["load-estimate-ms-per-mib"] = \
              profile["budgets"]["loadEstimateMsPerMiB"]
        if "assemblyEstimateMsPerMiB" in profile["budgets"]:
            parameters[actor]["assembly-estimate-ms-per-mib"] = \
              profile["budgets"]["assemblyEstimateMsPerMiB"]
        if "acquisitionSessionEstablishMs" in profile["budgets"]:
            parameters[actor]["acquisition-session-establish-ms"] = \
              profile["budgets"]["acquisitionSessionEstablishMs"]
        if "queueWaitBoundMsPerItem" in profile["budgets"]:
            parameters[actor]["queue-wait-bound-ms-per-item"] = \
              profile["budgets"]["queueWaitBoundMsPerItem"]
        if model_cache is not None:
            parameters[actor]["cache-compatibility-source-dir"] = model_cache["source_directory"]
        if session_layers:
            # Allow two full 64-layer TP ranks (130 sessions each) to coexist
            # during a cross-turn rank switch before idle eviction runs.
            parameters[actor]["runner-cache-entries"] = 4 * session_layers + 8
        if tensor_layers and profile.get("tensorProjection") and provider_cpus == 3:
            parameters[actor].update({"handler-threads": 1, "ack-threads": 0})
        if wired:
            parameters[actor]["capture-complete-kv-state"] = False
    declared_cpu_ops = catalog["recipe"].get("declared_cpu_ops")
    if declared_cpu_ops is not None:
        if (not isinstance(declared_cpu_ops, list) or not declared_cpu_ops or
                any(not isinstance(op, str) or not re.fullmatch(r"[A-Za-z0-9_]+", op)
                    for op in declared_cpu_ops) or
                len(set(declared_cpu_ops)) != len(declared_cpu_ops)):
            raise ValueError("DEPLOYMENT_CATALOG_DECLARED_CPU_OPS_INVALID")
        for actor in provider_roles:
            if parameters[actor].get("offer-backend") == "onnxruntime-cuda":
                parameters[actor]["declared-cpu-ops"] = ",".join(declared_cpu_ops)
    cuda_runtime = cuda_runtime_parameters(profile.get("cudaRuntimeOptions"))
    for actor in provider_roles:
        if parameters[actor].get("offer-backend") == "onnxruntime-cuda":
            parameters[actor].update(cuda_runtime)
    trust = inputs / "trust-schema.conf"
    trust.write_text(render_anchored_probe_validation_schema(
        namespace, certificates.values(), sync_prefix=network["group"]))
    release = (placement["release"] if placement is not None
               else dict(prefix=str(prefix), manifest=str(install_receipt)))
    if placement is not None:
        # A Slurm allocation runs the sealed in-image release; the host prefix
        # only prepared and checked these inputs.
        platform = placement["platform"]
    elif local_projection is not None:
        if local_projection["platform"] == "minindn":
            topology = inputs / "topology.conf"
            shutil.copyfile(local_projection["topology_source"], topology)
            platform = dict(kind="minindn", topology=str(topology),
                            topology_sha256="sha256:" + file_digest(topology))
            if local_projection.get("egress") is not None:
                platform["egress"] = local_projection["egress"]
            if local_projection.get("forwarder") is not None:
                platform["forwarder"] = local_projection["forwarder"]
            if local_projection.get("mtu") is not None:
                platform["mtu"] = local_projection["mtu"]
        else:
            platform = dict(kind="host")
    else:
        topology = inputs / "topology.conf"
        shutil.copyfile(contained_file(resources, topology_resource), topology)
        platform = dict(kind="minindn", topology=str(topology),
                        topology_sha256="sha256:" + file_digest(topology))
    policy = inputs / "controller-policy.info"
    policy.write_text(policy_text(
        identities, network, provider_roles, selection_providers=selection_providers))
    model = profile["model"]
    service = dict(model=model["name"], modelFamily=model["family"], modelFormat="onnx",
                   modelRepository=model["repository"], modelRevision=model["revision"],
                   dtype=model["precision"], quantization=model["quantization"],
                   runtimeBackend="onnxruntime",
                   plannerKind=local_projection["plannerKind"] if local_projection is not None
                       else "native-qwen-tensor-parallel" if tensor_parallel
                       else "native-qwen-hybrid" if layout is not None and
                           any(degree > 1 for degree in splitter["tensor_degrees"])
                       else "native-qwen-layer",
                   roles=roles, dependencies=[])
    plan_path, service_manifest = inputs / "plan.json", inputs / "service-manifest.json"
    write_json(plan_path, {"version": 2, "services": [dict(service, service=network["service"],
        executionPolicy="DATA_DRIVEN_V2", schemaVersion=3)]})
    write_json(service_manifest, {"version": 2, "services": [dict(service, name=network["service"], artifacts=[])]})
    package_digest = "sha256:" + file_digest(asset_manifest)
    # Only a catalog that asks for a pinned initializer object gets one.  An
    # inline-initializer catalog (the DeepSeek toy export) derives its canonical
    # initializer content identity from the source bytes; handing its actors a
    # second object would make the native reader compare against an object the
    # graph never uses, and the assembled role model would keep external
    # constants that ONNX Runtime cannot use for shape inference.
    pins_initializer = "source" not in catalog or "initializer_file" in catalog["source"]
    catalog["source"] = {
        "file": str(assets["canonicalGraph"]), "bytes": graph_row["bytes"],
        "digest": "sha256:" + graph_row["sha256"],
        "canonical_graph_digest": profile["canonicalGraphIdentity"],
        "model_manifest_digest": package_digest,
        "data_name": identities["requester"] + "/source/" + graph_row["sha256"]}
    if pins_initializer:
        catalog["source"].update(
            initializer_file=str(assets["canonicalWeights"]),
            initializer_bytes=weight_row["bytes"],
            initializer_digest="sha256:" + weight_row["sha256"])
    # Material bundling policy, when the catalog declares one.
    #
    # The intent was to carry `prepared-role-v1` through: it publishes one object
    # per prepared role (plus metadata), while the fallback publishes one object
    # per graph node, which can exceed the bounded object count on a whole-region
    # layout. Measured against the inputs this repository actually ships, that
    # branch has never executed: `fixtures/native-deployment/qwen06b-catalog.json`
    # has no `publication` key, and neither did it at `bc8d4fa1c`. So every Qwen
    # deployment — including the TP one — takes the per-graph-node fallback.
    #
    # This is recorded rather than silently "fixed": an earlier form indexed
    # `catalog["publication"]` directly and raised KeyError for every deployment
    # using the checked-in catalog, which means the intended policy was never in
    # effect and no run has validated it. If a future catalog sets the field it is
    # carried through unchanged; until then the comment states what happens.
    publication = {
        "artifact_root": identities["requester"] + "/model-artifacts/" + graph_row["sha256"],
        "package_manifest_digest": package_digest,
        "max_publication_bytes": catalog["recipe"]["max_source_bytes"] +
            catalog["recipe"]["max_assembled_bytes"] + profile["budgets"]["publicationMarginBytes"]}
    if "material_bundle_policy" in catalog.get("publication", {}):
        publication["material_bundle_policy"] = catalog["publication"]["material_bundle_policy"]
    if "stored_part_material_bytes" in catalog.get("publication", {}):
        publication["stored_part_material_bytes"] = catalog["publication"]["stored_part_material_bytes"]
    catalog["publication"] = publication
    # Slurm stores the frozen deployment under evidence; that tree must stay read-only.
    output_root = root / ("outputs" if placement is not None else "evidence")
    turns, frozen = [], []
    if local_projection is not None:
        # A local profile carries the frozen token sequence and generation
        # parameters; the host never re-renders text or runs a tokenizer.
        for index, fixture in enumerate(local_projection["turns"]):
            input_path = inputs / ("turn-" + str(index) + "-input.bin")
            input_path.write_bytes(encode_native_input_bundle(
                fixture["input_tokens"], "input_ids"))
            options = dict(fixture["generation"])
            options["generationId"] = fixture["generation_id"] or secrets.token_hex(16)
            options["maxNewTokens"] = fixture["max_new_tokens"]
            options_path = inputs / ("turn-" + str(index) + "-options.json")
            write_json(options_path, options)
            turns.append(dict(input_file=str(input_path), options_file=str(options_path),
                              output_file=str(output_root / ("turn-" + str(index) + "-output.json"))))
            if use_conversation:
                turns[-1]["checkpoint_output_file"] = str(
                    output_root / ("turn-" + str(index) + "-checkpoint.json"))
            frozen.append(dict(token_ids=fixture["input_tokens"],
                               input_sha256=file_digest(input_path),
                               options_sha256=file_digest(options_path)))
    else:
        rendering = profile["rendering"]
        for index, text in enumerate(profile["turns"]):
            rendered = (rendering["priorTurnSuffix"] if index else "") + rendering["userPrefix"] + text + rendering["assistantSuffix"]
            text_path = inputs / ("turn-" + str(index) + "-prompt.txt")
            text_path.write_text(rendered)
            encoded = json.loads(run(native_command([
                native_prefix / "bin/ndnsf-di-tokenize-input", "--tokenizer", assets["tokenizer"],
                "--tokenizer-digest", "sha256:" + recipe["files"]["tokenizer"]["sha256"],
                "--text-file", text_path, "--no-special-tokens"], operator_home,
                (inputs, assets["tokenizer"])), env, root))
            if (len(encoded["tokenIds"]) != rendering["inputTokens"][index] or
                    encoded["decodedText"] != rendered or encoded["addSpecialTokens"] is not False):
                raise ValueError("DEPLOYMENT_PROMPT_TOKENIZATION_MISMATCH: turn " + str(index))
            input_path = inputs / ("turn-" + str(index) + "-input.bin")
            input_path.write_bytes(bytes.fromhex(encoded["tensorBundleHex"]))
            options = generation_options.copy()
            options.update(generationId=secrets.token_hex(16), tokenizerDigest=encoded["tokenizerDigest"],
                           maxNewTokens=rendering["maxNewTokens"][index])
            options_path = inputs / ("turn-" + str(index) + "-options.json")
            write_json(options_path, options)
            turns.append(dict(input_file=str(input_path), options_file=str(options_path),
                              output_file=str(output_root / ("turn-" + str(index) + "-output.json")),
                              checkpoint_output_file=str(output_root / ("turn-" + str(index) + "-checkpoint.json"))))
            frozen.append(dict(text=text, rendered=rendered, token_ids=encoded["tokenIds"],
                               input_sha256=file_digest(input_path), options_sha256=file_digest(options_path)))
    candidate_inputs = profile if layout is None else dict(profile=profile, layout=layout)
    candidate_digest = digest(json.dumps(candidate_inputs, sort_keys=True, separators=(",", ":")).encode())
    security_digest = digest((namespace + "/security-domain/v1").encode())
    request = dict(service=network["service"], task="text-generation", generation_mode="TOKEN_STREAMING",
        options_file=turns[0]["options_file"], provider_names=[identities[actor] for actor in provider_roles],
        max_candidates=1, max_reentries=1, max_policy_ms=60000, max_event_retries=8,
        ack_timeout_ms=ack_timeout_ms, interest_lifetime_ms=5000,
        timeout_ms=profile["budgets"]["requestTimeoutMs"], no_progress_ms=profile["budgets"]["noProgressMs"],
        task_descriptor_digest=profile["requestIdentities"]["taskDescriptor"],
        adapter_composition_digest=profile["requestIdentities"]["adapterComposition"],
        input_layout_digest=profile["requestIdentities"]["inputLayout"], security_policy_digest=security_digest,
        tokenizer_digest="sha256:" + recipe["files"]["tokenizer"]["sha256"])
    # The generation contract carries the tokenizer digest, so the canonical
    # model publication must bind the same tokenizer for every profile, not
    # only the selection-projected ones: otherwise the published manifest has
    # no metadata.tokenizerDigest and the Provider rejects it with
    # DI_FILESYSTEM_TOKENIZER_MISMATCH.
    publication["tokenizer_digest"] = request["tokenizer_digest"]
    request["tokenizer_file"] = str(assets["tokenizer"])
    if local_projection is not None:
        if final_only:
            request.update(generation_mode="TOKEN_FINAL", output_mode="FULL",
                           workload=dict(mode="closed-loop", concurrency=1, interval_ms=0))
        elif not use_conversation:
            request["independent_requests"] = True
        request.update(local_projection["placement_options"])
        if (request.get("placement_score_mode") in ("request-cost", "request-cost-v2",
                                                    "learned-cost", "linear-rank") and
                catalog["splitter"]["kind"] == "QWEN" and
                catalog["splitter"].get("adaptive") is not True):
            catalog["request_transfer_profiles"] = qwen_transfer_profiles(
                catalog, assets["canonicalGraph"], Path(turns[0]["input_file"]).read_bytes(),
                len(frozen[0]["token_ids"]))
    actors = []
    for actor, identity in identities.items():
        kind = "provider" if actor in provider_roles else "artifact-authority" if actor == "authority" else actor
        local_devices = (local_projection["provider_devices"].get(actor, [])
                         if local_projection is not None else devices_by_provider.get(actor, []))
        cpus = len(provider_roles.get(actor, ())) or 1
        if kind == "provider":
            if actor in selection_providers:
                cpus = selection_providers[actor]["cpus"]
            elif provider_cpus is not None:
                cpus = provider_cpus
        actors.append(dict(id=actor, kind=kind, identity=identity, node=actor_nodes[actor],
            credential_home=str(homes[actor]), external=False,
            resources=dict(cpus=cpus,
                           gpu_devices=local_devices,
                           allow_sharing=(bool(local_projection.get("allow_sharing"))
                                          if (local_projection is not None and actor in provider_roles)
                                          else True)),
            parameters=parameters.get(actor, {})))
    for actor in actors:
        if actor["kind"] == "controller":
            actor["file_keyring"] = str(controller_keyring)
        elif actor["kind"] == "requester":
            actor["file_keyring"] = str(requester_keyring)
    publication_source = dict(model_name=catalog["model"]["model_name"],
        model_content_digest=catalog["model"]["content_digest"],
        canonical_source_digest="sha256:" + graph_row["sha256"],
        artifact_profile_digest=catalog["recipe"]["artifact_profile_digest"])
    publication_source["tokenizer_digest"] = request["tokenizer_digest"]
    if pins_initializer:
        publication_source["initializer_object_digest"] = "sha256:" + weight_row["sha256"]
    authority = dict(authority_private_key_file=str(authority_key[0]),
        requester_public_key_files={identities["requester"]: str(requester_key[1])},
        content_key_file=str(content_key), content_key_id=content_key_id, protection_epoch="epoch-1",
        recipient_public_key_files=recipients, allowed_model_manifests=[package_digest],
        publication_sources={package_digest: publication_source})
    admission_entries = [dict(provider=identities[actor], service=network["service"], signerKeyId=offers[actor][2],
        keyLocatorPrefix=offer_signers[actor]["keyName"],
        certificateName=offer_signers[actor]["certificateName"])
        for actor in provider_roles]
    if not uses_repo_source:
        model_input = dict(model_cache) if model_cache is not None else placement["model_input"]
    if model_cache is not None:
        model_input = dict(model_cache)
    elif not uses_repo_source:
        model_input = placement["model_input"]
    else:
        model_input = dict(
            mode="source", repo_target=dict(repo_node=identities["repo"],
                provider_identity=identities["repo"], service_prefix=network["repo_service"]),
            preparation_state_file=str(root / "private-model/preparation.json"),
            private_handle_file=str(root / "private-model/handle.json"))
    requester = dict(schema="ndnsf-di-native-requester-v1", catalog=catalog, request=request, turns=turns,
        model_input=model_input,
        grant=dict(requester_private_key_file=str(requester_key[0]), authority_public_key_file=str(authority_key[1]),
            authority_identity=identities["authority"], authority_service=network["artifact_service"], protection_epoch="epoch-1"),
        limits=dict(bootstrap_ms=profile["budgets"]["bootstrapMs"], max_prepared_entries=8,
            large_data_ims_limit=profile["budgets"]["largeDataImsLimit"],
            max_prepared_bytes=profile["budgets"].get("maxPreparedBytes", 6417469728),
            max_assembled_bytes=catalog["recipe"]["max_assembled_bytes"],
            max_source_bytes=catalog["recipe"]["max_source_bytes"]),
        # Same reason as the Providers: `cluster` binds this per boot.
        offer_admission=dict(candidate_digest=candidate_digest, public_key_files={key[2]: str(key[1]) for key in offers.values()},
            policy=dict(schema="spec180-provider-offer-trust-v1", candidateId=candidate_digest[7:],
                candidateDigest=candidate_digest, trustSchema=namespace + "/trust", entries=admission_entries)))
    if any("next_mbps" in row for row in platform.get("egress", [])):
        requester.update(test_only=True, test_network_barrier=dict(
            ready_file=str(output_root / "network-ready"),
            release_file=str(output_root / "network-continue"), timeout_ms=30000))
    if use_conversation:
        requester["conversation"] = dict(schema="ndnsf-di-native-conversation-v1",
            owner=dict(requester_identity=identities["requester"], service_name=network["service"], security_domain_digest=security_digest),
            journal=dict(identity=profile["id"] if explicit_inputs is not None
                         else "qwen-cpu-continuous-generation", state_root=str(root / "journal"),
                quota_bytes=profile["budgets"]["journalBytes"], keys=[dict(id="active", file=str(journal_key))]),
            turn=dict(mode="FULL_CONTEXT", retention_duration_ms=profile["budgets"]["conversationRetentionMs"]))
    if not dynamic and (layout is not None or wired or explicit_inputs is not None):
        requester["fixed_placement"] = {"role_providers": {
            role: identities[actor] for actor, actor_roles in provider_roles.items() for role in actor_roles}}
    deployment_id = profile["id"] + "-" + secrets.token_hex(4)
    runtime_root = root
    if placement is not None:
        # The child job owns this path on each node. The control and evidence
        # directories still have to be visible from both the owner and child.
        scratch_id = hashlib.sha256(f"{root}/{deployment_id}".encode()).hexdigest()[:20]
        runtime_root = Path('/tmp') / f'ndnsf-di-{scratch_id}'
    config = dict(schema="ndnsf-di-deployment-v1", deployment_id=deployment_id,
        release=release,
        platform=platform,
        nodes=[dict(id=row["id"], host=row["host"], cpus=row["cpus"], gpu_devices=row["gpu_devices"],
            nfd=dict(mode="managed", socket=str(runtime_root / "sockets" / (row["id"] + ".sock")),
                     address="127.0.0.1", port=6363))
            for row in (local_projection["nodes"] if local_projection is not None else
                        [dict(id=name, host=name, cpus=6,
                              gpu_devices=_node_gpu_devices(name, provider_nodes, provider_devices))
                         for name in node_names])],
        actors=actors, network=network,
        security=dict(trust_schema=str(trust), controller_certificate=str(certificates["controller"]), controller_policy=str(policy)),
        storage=dict(state_root=str(root / "state"), evidence_root=str(root / "evidence"),
            scratch_root=str(runtime_root / "scratch"),
            cache_root=str(root / "cache"), repo_root=str(root / "repo"), max_bytes=profile["budgets"]["storageBytes"]),
        model=dict(plan=str(plan_path), manifest=str(service_manifest), tokenizer=str(assets["tokenizer"])),
        requester=requester, artifact_authority=dict(schema="ndnsf-di-native-authority-v1", authority=authority,
            max_grant_ttl_ms=profile["budgets"]["conversationRetentionMs"], permission_bootstrap_ms=profile["budgets"]["permissionWaitMs"]))
    if placement is not None:
        if single_node_slurm_placement(placement):
            apply_slurm_single_node_placement(config, placement)
        else:
            apply_slurm_placement(config, placement)
    output = root / "deployment.json"
    write_json(output, config)
    run([prefix / "bin/ndnsf-di", "cluster", "check", "--config", output], env, root)
    # Reuse the installed owner and native schema enumerator, not a Python
    # interpretation of trust rules or an experiment-only PIB bypass.
    trust_code = '''
import json,os,sys
import ndnsf_di_launcher
ndnsf_di_launcher._bind_package_root()
from ndnsf_distributed_inference.ops.deployment_config import load_deployment
from ndnsf_distributed_inference.ops.cluster import _inspect_trust_resources
from ndnsf_distributed_inference.ops.trust_resources import admit_resources, inspect_resources
config = load_deployment(sys.argv[1])
if config['platform']['kind'] == 'slurm-apptainer':
    schema = config['security']['trust_schema']
    env = {name: os.environ[name] for name in ('TMPDIR', 'APPTAINER_TMPDIR', 'APPTAINER_CACHEDIR')
           if name in os.environ}
    env.update(PATH='/usr/local/bin:/usr/bin:/bin', NDN_LOG='*=NONE')
    resources, proof = inspect_resources([*json.loads(sys.argv[2]), '--trust-resources', schema], schema,
                                        env, 30)
    admit_resources(config, resources)
else:
    proof = _inspect_trust_resources(config, 30)
print(json.dumps(proof))
'''
    trust_command = native_command([identity_check], operator_home, (inputs,))
    trust_proof = json.loads(run([interpreter, '-I', '-B', '-c', trust_code, output,
                                 json.dumps(list(map(str, trust_command)))], env, root))
    write_json(inputs / 'trust-resource-proof.json', trust_proof)
    if local_projection is not None:
        write_json(root / "frozen-inputs.json", dict(
            tokenizer_sha256=recipe["files"]["tokenizer"]["sha256"], turns=frozen,
            new_tokens=[len(turn["input_tokens"]) for turn in local_projection["turns"]],
            output_budget=[turn["max_new_tokens"] for turn in local_projection["turns"]],
            expected_committed_prefix=local_projection["expected_committed_prefix"]))
    else:
        write_json(root / "frozen-inputs.json", dict(tokenizer_sha256=recipe["files"]["tokenizer"]["sha256"], turns=frozen,
            new_tokens=rendering["inputTokens"], output_budget=rendering["maxNewTokens"], expected_committed_prefix=rendering["expectedCommittedPrefix"]))
    write_json(root / "preparation-receipt.json", dict(schema="ndnsf-deployment-preparation-v1",
        status="CONFIGURATION_AND_NATIVE_INPUTS_CHECKED", namespace=namespace, profile=profile["id"],
        provider_signing=profile.get("providerSigning", DEFAULT_SIGNING_SCHEME),
        ecdsa_signing_roles=ecdsa_roles,
        signing_fallbacks=signing_fallbacks,
        asset_manifest=str(asset_manifest), asset_manifest_sha256=file_digest(asset_manifest),
        deployment_sha256=file_digest(output), install_manifest_sha256=file_digest(install_receipt),
        platform_facilities=facilities, actors_launched=False,
        qualification="Configuration, credentials and native resource inputs checked; runtime admission/inference NOT_RUN."))
    return output


def reject_ephemeral_work_root(root, *, needs_persistent):
    """A Slurm deployment or a durable conversation journal needs host persistence."""
    if needs_persistent and any(
            root == base or base in root.parents for base in
            (Path('/tmp'), Path('/run'), Path('/dev/shm'))):
        raise ValueError("DEPLOYMENT_PERSISTENT_WORK_ROOT_REQUIRED: deployment state")


def interrupted(signum, frame):
    raise KeyboardInterrupt("deployment preparation cancelled by signal " + str(signum))


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    profiles = parser.add_mutually_exclusive_group(required=True)
    profiles.add_argument("--profile", choices=(TP_PROFILE, *PIPELINE_PROFILES,
                                               HYBRID_PROFILE, TP_CUDA_PROFILE,
                                               QWEN4B_TP_CUDA_PROFILE,
                                               *PIPELINE_CUDA_PROFILES, SINGLE_CUDA_PROFILE,
                                               HYBRID_CUDA_PROFILE, *WIRED_VARIANTS))
    profiles.add_argument("--profile-file", type=Path,
                          help="committed inputs for an explicit two-provider Slurm deployment")
    profiles.add_argument("--local-profile-file", type=Path,
                          help="verified workload inputs for a local or Slurm deployment")
    parser.add_argument("--provider-signing", choices=("rsa", "ecdsa"), default=None,
                        help="Data/Interest signing scheme for Providers and the Requester "
                             "(default ecdsa; falls back to RSA when no ECDSA certificate can be created)")
    parser.add_argument("--benchmark-turns", type=Path,
                        help="use a pinned workload with a built-in local model profile")
    parser.add_argument("--provider-cpus", type=int,
                        help="CPU count per Provider for a built-in local MiniNDN profile")
    parser.add_argument("--tensor-rank-weights", type=int, nargs=2, metavar=("RANK0", "RANK1"),
                        help="relative shard sizes for the two-rank local Qwen TP profile")
    tensor_projection = parser.add_mutually_exclusive_group()
    tensor_projection.add_argument("--tensor-full-k", dest="tensor_projection", action="store_const",
                                   const="full-k",
                                   help="preserve the accumulation axis and shard output channels")
    tensor_projection.add_argument("--tensor-full-k-local-output", dest="tensor_projection",
                                   action="store_const", const="full-k-local-output",
                                   help="gather projected inputs and compute the full O/down output per rank")
    parser.add_argument("--prefix", required=True, type=Path)
    material = parser.add_mutually_exclusive_group()
    material.add_argument("--model-cache-dir", type=Path,
                          help="existing cache directory (local default: ~/.cache/ndnsf-di/models)")
    material.add_argument("--use-repo", action="store_true",
                          help="publish the local experiment model through Repo")
    parser.add_argument("--asset-manifest", required=True, type=Path)
    parser.add_argument("--work-root", required=True, type=Path)
    parser.add_argument("--namespace", required=True)
    parser.add_argument("--slurm-placement", type=Path,
                        help="explicit Slurm placement: two nodes with one Provider each, or one node "
                             "with a distinct allocation GPU per Provider")
    parser.add_argument("--slurm-image-tools", action="store_true",
                        help="run candidate native tools via Apptainer and use the host Ops prefix")
    parser.add_argument("--skip-gpu-precheck", action="store_true",
                        help="local projection validation only: report the GPU precheck as SKIPPED "
                             "instead of requiring the requested allocation; never use for submission")
    parser.add_argument("--ack-timeout-ms", type=int, default=1000,
                        help="ACK collection window in milliseconds (default 1000; "
                             "the native RequestOptions default is 5000)")
    parser.add_argument("--offline", action="store_true", help="all inputs must be local; this tool never downloads")
    parser.add_argument("--plan", action="store_true", help="validate prerequisites and print the preparation plan without writes")
    args = parser.parse_args(argv)
    owned = False
    image_scratch = None
    root = args.work_root.absolute()
    try:
        placement = load_slurm_placement(args.slurm_placement) if args.slurm_placement else None
        single_node = placement is not None and single_node_slurm_placement(placement)
        if placement is not None and (args.use_repo or args.model_cache_dir is not None):
            raise ValueError("DEPLOYMENT_SLURM_MODEL_INPUT_FROM_PLACEMENT")
        cache_root = args.model_cache_dir
        if placement is None and not args.use_repo and cache_root is None:
            cache_root = Path.home() / ".cache" / "ndnsf-di" / "models"
        if args.slurm_image_tools and placement is None:
            raise ValueError("DEPLOYMENT_IMAGE_TOOLS_REQUIRE_SLURM_PLACEMENT")
        if args.profile_file is not None and placement is None:
            raise ValueError("DEPLOYMENT_PROFILE_FILE_REQUIRES_SLURM_PLACEMENT")
        if args.profile_file is not None and single_node:
            raise ValueError("DEPLOYMENT_PROFILE_FILE_REQUIRES_TWO_NODE_SLURM_PLACEMENT")
        if placement is not None and placement["model_input"]["mode"] == "source":
            if args.local_profile_file is None:
                raise ValueError("DEPLOYMENT_SLURM_REPO_SOURCE_REQUIRES_EXPLICIT_PROFILE")
        if single_node and args.local_profile_file is None:
            raise ValueError("DEPLOYMENT_SINGLE_NODE_SLURM_PLACEMENT_REQUIRES_LOCAL_PROFILE")
        if args.benchmark_turns is not None and (args.profile is None or placement is not None):
            raise ValueError("DEPLOYMENT_BENCHMARK_TURNS_REQUIRES_LOCAL_BUILTIN_PROFILE")
        if args.provider_cpus is not None:
            if args.profile is None or placement is not None:
                raise ValueError("DEPLOYMENT_PROVIDER_CPUS_REQUIRES_LOCAL_BUILTIN_PROFILE")
            if args.provider_cpus <= 0:
                raise ValueError("DEPLOYMENT_PROVIDER_CPUS_MUST_BE_POSITIVE")
        if args.tensor_rank_weights is not None:
            if args.profile not in (TP_PROFILE, WIRED_TP) or placement is not None:
                raise ValueError("DEPLOYMENT_TENSOR_RANK_WEIGHTS_REQUIRES_LOCAL_TP_PROFILE")
            if any(not 0 < weight <= 2**31 - 1 for weight in args.tensor_rank_weights):
                raise ValueError("DEPLOYMENT_TENSOR_RANK_WEIGHTS_INVALID")
            divisor = math.gcd(*args.tensor_rank_weights)
            args.tensor_rank_weights = [weight // divisor for weight in args.tensor_rank_weights]
        if args.tensor_projection and (args.profile not in (TP_PROFILE, WIRED_TP) or placement is not None):
            raise ValueError("DEPLOYMENT_TENSOR_FULL_K_REQUIRES_LOCAL_TP_PROFILE")
        if re.fullmatch(r"/(?:[A-Za-z0-9_.-]+/)*[A-Za-z0-9_.-]+", args.namespace) is None:
            raise ValueError("DEPLOYMENT_NAMESPACE_INVALID")
        if not args.prefix.is_absolute() or not args.asset_manifest.is_absolute() or not args.work_root.is_absolute():
            raise ValueError("DEPLOYMENT_PATHS_MUST_BE_ABSOLUTE")
        if root.exists() or root.is_symlink() or not root.parent.is_dir():
            raise ValueError("DEPLOYMENT_WORK_ROOT_MUST_BE_NEW_WITH_EXISTING_PARENT")
        if any(path.is_symlink() for path in (root, *root.parents)):
            raise ValueError("DEPLOYMENT_WORK_ROOT_SYMLINK_REJECTED")
        # Profiles that open a durable Conversation journal must match its
        # native admission contract before generating credentials, without a
        # test-only ephemeral-root override in an experiment configuration.
        # An explicit local independent-request profile owns no journal.
        reject_ephemeral_work_root(
            root, needs_persistent=args.local_profile_file is None or placement is not None)
        prefix = args.prefix.resolve(strict=True)
        resources = prefix / "share/ndnsf/Experiments"
        tool_path = str(prefix / "bin") + ":/usr/local/bin:/usr/bin:/bin"
        env = dict(PATH=tool_path, LANG="C.UTF-8",
                   LC_ALL="C.UTF-8", PYTHONNOUSERSITE="1")
        extra = ()
        if args.profile in WIRED_VARIANTS:
            extra = (WIRED_PROFILE, "Topology/spec270-wired-star.conf",
                     WIRED_FULL_CATALOG if args.profile == WIRED_SINGLE
                     else "fixtures/native-deployment/qwen06b-pp14-catalog.json")
        elif args.profile in (HYBRID_PROFILE, HYBRID_CUDA_PROFILE):
            extra = ("fixtures/native-deployment/four-provider.conf",)
        if args.profile in CUDA_PROFILES:
            extra = (*extra, *CUDA_PROFILE_RESOURCES)
        if args.slurm_image_tools:
            image_scratch = tempfile.TemporaryDirectory(prefix="ndnsf-di-prepare-", dir="/tmp")
            env.update(TMPDIR=image_scratch.name, APPTAINER_TMPDIR=image_scratch.name,
                       APPTAINER_DISABLE_CACHE="true")
            resources = Path(__file__).resolve().parent
            receipt = check_slurm_image_inputs(placement, resources, env)
        else:
            receipt = installed_inputs(prefix, extra,
                                       prepare_source_cache=cache_root is not None)
        explicit_inputs = None
        local_projection = None
        if args.profile_file is not None:
            profile, recipe, catalog, generation_options, roles = load_explicit_profile(args.profile_file)
            layout = None
            explicit_inputs = (catalog, generation_options, roles)
        elif args.local_profile_file is not None:
            (profile, recipe, catalog, generation_options, roles,
             local_projection) = load_local_profile(args.local_profile_file)
            if single_node:
                local_projection = apply_slurm_single_node_projection(local_projection, placement)
            elif placement is not None:
                local_projection = apply_slurm_multi_node_projection(local_projection, placement)
            layout = None
            explicit_inputs = (catalog, generation_options, roles)
        elif args.profile in WIRED_VARIANTS:
            profile = read_json(contained_file(resources, WIRED_PROFILE))
            layout = None
            profile.update(id=args.profile, catalog=profile.pop("catalogs")[args.profile])
            if args.profile == WIRED_SINGLE:
                profile["providers"] = 1
                del profile["actorNodes"]["provider-1"]
            if (profile["topology"] not in extra or
                    any(profile[field] not in (*extra, *PREPARATION_RESOURCES)
                        for field in ("catalog", "generationOptions"))):
                raise ValueError("DEPLOYMENT_PROFILE_RESOURCE_UNVERIFIED")
        else:
            profile, layout = load_profile(resources, args.profile)
        if explicit_inputs is None:
            recipe = read_json(contained_file(resources, f"recipes/{profile['assetRecipe']}.json"))
        if (explicit_inputs is not None and
                "stored_part_material_bytes" in catalog.get("publication", {})):
            raise ValueError("DEPLOYMENT_MULTIPART_REQUIRES_PUBLISH_STORED_PREPARATION")
        assets = validate_manifest(args.asset_manifest, recipe)
        model_cache = None
        if cache_root is not None:
            if (not cache_root.is_absolute() or cache_root.is_symlink() or
                    ((args.model_cache_dir is not None or cache_root.exists()) and
                     not cache_root.is_dir())):
                raise ValueError("DEPLOYMENT_MODEL_CACHE_DIR_INVALID")
        if cache_root is not None and not args.plan:
            if args.model_cache_dir is None:
                cache_root.mkdir(mode=0o700, parents=True, exist_ok=True)
            # The native preparer owns the cache layout: one sealed package in,
            # one reusable source-cache entry out. It validates the recipe
            # identity and every object digest before an atomic publish.
            recipe_file = cache_root / (".prepare-recipe-" + secrets.token_hex(8) + ".json")
            recipe_file.write_text(json.dumps(recipe, sort_keys=True, separators=(",", ":")))
            recipe_file.chmod(0o600)
            try:
                command = [str(prefix / "bin/di-prepare-model-cache"),
                           "--asset-manifest", str(args.asset_manifest),
                           "--recipe", str(recipe_file),
                           "--cache-root", str(cache_root)]
                completed = subprocess.run(command, stdin=subprocess.DEVNULL,
                                           capture_output=True, text=True, timeout=3600,
                                           env=dict(env, LD_LIBRARY_PATH=str(prefix / "lib")))
                if completed.returncode != 0:
                    raise ValueError("DEPLOYMENT_MODEL_CACHE_PREPARE_FAILED: " +
                                     completed.stderr.strip())
                handle = json.loads(completed.stdout)
                if (handle.get("schema") != "ndnsf-di-model-source-cache-handle-v1" or
                        not handle.get("directory") or not handle.get("entryId")):
                    raise ValueError("DEPLOYMENT_MODEL_CACHE_HANDLE_INVALID")
                model_cache = dict(mode="source-cache",
                                   source_directory=handle["directory"],
                                   source_namespace=handle["entryId"])
            finally:
                recipe_file.unlink(missing_ok=True)
        if args.tensor_rank_weights is not None:
            profile["tensorRankWeights"] = args.tensor_rank_weights
        if args.tensor_projection:
            profile["tensorProjection"] = args.tensor_projection
        if args.benchmark_turns is not None:
            apply_benchmark_turns(profile, args.benchmark_turns)
        if placement is not None and local_projection is None:
            if explicit_inputs is not None:
                turns = placement.get("turns", profile["turns"])
            else:
                if layout is None or layout["stageProviders"] != [0, 1]:
                    raise ValueError("DEPLOYMENT_SLURM_REQUIRES_DISTRIBUTED_PIPELINE_PROFILE")
                turns = placement.get("turns", layout.get("slurmTurns"))
            if turns is None:
                raise ValueError("DEPLOYMENT_SLURM_TURNS_REQUIRED")
            profile["turns"] = turns
            profile["rendering"].update(inputTokens=[32, 32], maxNewTokens=[32, 32],
                                        expectedCommittedPrefix=[64, 128])
        args.provider_signing = resolve_signing_scheme(
            args.provider_signing, profile.get("providerSigning"))
        profile["providerSigning"] = args.provider_signing
        if explicit_inputs is None:
            for field in ("catalog", "generationOptions"):
                contained_file(resources, profile[field])
        ndnsec = "/opt/ndn-base/bin/ndnsec" if args.slurm_image_tools else shutil.which("ndnsec", path=tool_path)
        openssl = shutil.which("openssl", path=tool_path)
        if not ndnsec or not openssl:
            raise ValueError("DEPLOYMENT_TOOL_MISSING: ndnsec and OpenSSL are required")
        # A single allocation node with a GPU reservation proves its device and
        # free-memory window before any credential or work root is created and
        # before any allocation is submitted, instead of leaving the failure to
        # a later Selection rejection.
        slurm_projection = None
        if single_node:
            provider_budgets = projected_provider_memory_budgets(
                local_projection, roles, catalog)
            required_mib = (max(row["peakMiB"] for row in provider_budgets.values())
                            if provider_budgets else None)
            minimum_mib = GPU_PREFLIGHT_MIN_MEMORY_MIB
            if placement.get("mps"):
                required_mib = sum(row.get("device_memory_mib", 0)
                                   for row in placement["providers"]) + 1
                minimum_mib = required_mib
            model = profile["model"]
            if (model["name"], model["family"], model["precision"], model["quantization"]) == (
                    "spec272-deepseek-v41-toy", "deepseek", "fp32", "none"):
                if not required_mib:
                    raise ValueError("DEPLOYMENT_SLURM_TOY_GPU_ROLE_BUDGET_REQUIRED")
                if any(not {"onnxruntime", "onnxruntime-cuda"}.intersection(row["backends"])
                       for row in catalog["splitter"]["resources_by_role"].values()):
                    raise ValueError("DEPLOYMENT_SLURM_TOY_GPU_BACKEND_REQUIRED")
                minimum_mib = required_mib
            if args.skip_gpu_precheck:
                gpu_report = dict(
                    status="SKIPPED",
                    gpuCount=placement["platform"]["slurm"]["gpu"]["count"],
                    requiredMiB=required_mib,
                    minimumDeviceMiB=minimum_mib,
                    candidates=[], rejected=[])
            else:
                gpu_report = preflight_gpu_candidates(
                    placement, required_mib, minimum_mib=minimum_mib)
                if gpu_report["status"] not in ("CANDIDATE", "UNAVAILABLE"):
                    raise ValueError("DEPLOYMENT_SLURM_GPU_PRECHECK_FAILED: " +
                                     json.dumps(gpu_report, sort_keys=True))
                if gpu_report["status"] == "UNAVAILABLE" and not args.plan:
                    raise ValueError("DEPLOYMENT_SLURM_GPU_PRECHECK_UNAVAILABLE: " +
                                     json.dumps(gpu_report, sort_keys=True))
            slurm_projection = slurm_single_node_projection_summary(
                profile, local_projection, placement, roles, catalog, gpu_report)
        if args.plan:
            steps = ["ndnsec isolated actor identities", "OpenSSL isolated Ed25519 keys",
                     "native prompt encoding",
                     "render anchored trust and native configuration",
                     "installed cluster check"]
            plan = dict(profile=profile["id"], prefix=str(prefix), work_root=str(root),
                provider_signing=args.provider_signing,
                namespace=args.namespace, asset_manifest=str(args.asset_manifest),
                steps=steps, actors_launched=False)
            if local_projection is not None and local_projection["placement_mode"] == "dynamic":
                plan.update(local_projection["placement_options"])
                plan["providers"] = [
                    dict(id=actor, node=node, gpu_devices=local_projection["provider_devices"][actor],
                         resources=local_projection["provider_resources"][actor])
                    for actor, node in zip(local_projection["provider_devices"],
                                           local_projection["provider_nodes"])]
            if cache_root is not None:
                steps.insert(0, "native model source cache preparation")
                plan["model_cache_dir"] = str(cache_root)
            if args.provider_cpus is not None:
                plan["provider_cpus"] = args.provider_cpus
            if args.tensor_rank_weights is not None:
                plan["tensor_rank_weights"] = args.tensor_rank_weights
            if args.tensor_projection:
                plan["tensor_projection"] = args.tensor_projection
            if slurm_projection is not None:
                steps.insert(0, "read-only Slurm GPU candidate precheck")
                plan["slurm_projection"] = slurm_projection
            elif placement is not None and local_projection is not None:
                plan.update(platform="slurm-apptainer", model_input="source",
                            nodes=local_projection["node_order"])
            print(json.dumps(plan))
            return 0
        if placement is not None and "cache_root" in placement["model_input"]:
            placement["model_input"] = prepare_source_cache(
                placement["model_input"]["cache_root"], args.asset_manifest, recipe, assets)
        interpreter = operator_interpreter(prefix)
        if placement is not None:
            facilities = {"platform": "slurm-apptainer", "allocation_checked": False}
        elif local_projection is not None and local_projection["platform"] == "host":
            facilities = {"platform": "host", "miniNDN": False}
        else:
            facilities = platform_facilities(interpreter, env)
        mask = os.umask(0o077)
        previous = signal.signal(signal.SIGTERM, interrupted)
        try:
            root.mkdir(mode=0o700)
            owned = True
            output = prepare(profile, layout, recipe, assets, args.asset_manifest, prefix, root,
                             args.namespace, receipt, ndnsec, openssl, env, resources,
                             interpreter, facilities, placement, explicit_inputs,
                             args.slurm_image_tools, local_projection,
                             provider_cpus=args.provider_cpus, model_cache=model_cache,
                             ack_timeout_ms=args.ack_timeout_ms)
        finally:
            signal.signal(signal.SIGTERM, previous)
            os.umask(mask)
        print(output)
        return 0
    except (Exception, KeyboardInterrupt) as error:
        if owned:
            shutil.rmtree(root)
        print("DEPLOYMENT_PREPARATION_FAILED: " + str(error), file=sys.stderr)
        return 2
    finally:
        if image_scratch is not None:
            image_scratch.cleanup()


if __name__ == "__main__":
    sys.exit(main())
