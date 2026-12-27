#!/usr/bin/env python3
"""Run the installed DI training probe on a star or two-site MiniNDN topology.

Host-side orchestration only: topology start/stop, credential and configuration
files, process start/stop, evidence collection and cleanup. Every protocol,
authorization, planning, placement and training decision stays in the installed
C++ entry points (`di-training-probe`, `di-native-provider`,
`App_ServiceController`, `DI_NativeArtifactAuthority`).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import runpy
import shlex
import shutil
import signal
import sqlite3
import struct
import subprocess
import sys
import time
import threading
import traceback
from datetime import datetime, timedelta, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "Experiments"))

from native_prefix_roles import configure_prefix_roles  # noqa: E402
from native_probe_validation_links import render_anchored_probe_validation_schema  # noqa: E402

PROBE_SERVICE = "/Inference/NativeUnary"
AUTHORITY_SERVICE = "/HELLO"
PROBE_SERVICE_PROBE = "/NDNSF/Network/Probe/v1"
PROTECTION_EPOCH = "epoch-1"


def digest_bytes(value: bytes) -> str:
    return "sha256:" + hashlib.sha256(value).hexdigest()


def file_digest(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return "sha256:" + digest.hexdigest()


def canonical_bytes(value: object) -> bytes:
    return json.dumps(value, ensure_ascii=False, sort_keys=True,
                      separators=(",", ":")).encode("utf-8")


def write_json(path: Path, value: object, mode: int | None = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2, sort_keys=True) + "\n",
                    encoding="utf-8")
    if mode is not None:
        path.chmod(mode)


def write_text(path: Path, value: str, mode: int | None = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(value, encoding="utf-8")
    if mode is not None:
        path.chmod(mode)


def run(command: list[str], *, env: dict | None = None, cwd: Path | None = None,
        timeout: float | None = 120, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(command, env=env, cwd=str(cwd) if cwd else None, check=check,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)


def ed25519_keypair(directory: Path, stem: str) -> tuple[Path, Path]:
    directory.mkdir(parents=True, exist_ok=True)
    private = directory / f"{stem}-private.pem"
    public = directory / f"{stem}-public.pem"
    run(["/usr/bin/openssl", "genpkey", "-algorithm", "ED25519", "-out", str(private)])
    run(["/usr/bin/openssl", "pkey", "-in", str(private), "-pubout", "-out", str(public)])
    private.chmod(0o600)
    public.chmod(0o644)
    return private, public


def public_key_id(public_path: Path) -> str:
    from cryptography.hazmat.primitives import serialization
    key = serialization.load_pem_public_key(public_path.read_bytes())
    return digest_bytes(key.public_bytes(serialization.Encoding.Raw,
                                         serialization.PublicFormat.Raw))


def pib_env(home: Path, node: str | None = None) -> dict:
    env = {
        "HOME": str(home),
        "PATH": "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "NDN_CLIENT_PIB": "pib-sqlite3:" + str(home / ".ndn"),
        "NDN_CLIENT_TPM": "tpm-file:",
        "NDN_LOG": "*=NONE",
    }
    if node is not None:
        env["NDN_CLIENT_TRANSPORT"] = f"unix:///run/nfd/{node}.sock"
    return env


ECDSA_SIGNING_KEY_ID = "ecdsa-signing"


def provision_identities(bootstrap: Path, root: str, identities: list[str],
                         ndnsec: Path) -> dict[str, dict[str, bytes]]:
    """Create the maintained split credentials in the bootstrap PIB.

    Each identity keeps an RSA default credential (NAC-ABE requirement) and an
    additional ECDSA signing key/certificate that the framework prefers for
    Data/Interest signatures.
    """
    (bootstrap / ".ndn").mkdir(parents=True, exist_ok=True)
    env = pib_env(bootstrap)
    not_before = (datetime.now(timezone.utc) - timedelta(minutes=1)).strftime("%Y%m%d%H%M%S")
    run([str(ndnsec), "key-gen", "-t", "e", root], env=env, timeout=60)
    certificates: dict[str, dict[str, bytes]] = {}
    for identity in identities:
        request = run([str(ndnsec), "key-gen", "-t", "r", "-n", identity], env=env,
                      timeout=120).stdout
        rsa_certificate = subprocess.run(
            [str(ndnsec), "cert-gen", "-s", root, "-i", "installed-training-probe",
             "--not-before", not_before, "-"], input=request, env=env, check=True,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120).stdout
        subprocess.run([str(ndnsec), "cert-install", "-I", "-"], input=rsa_certificate, env=env,
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=60)
        signing_request = run([str(ndnsec), "key-gen", "-n", "-t", "e", "--keyid",
                               ECDSA_SIGNING_KEY_ID, identity], env=env, timeout=120).stdout
        request_path = bootstrap / "ecdsa-request.cert"
        request_path.write_bytes(signing_request)
        ecdsa_certificate = run([str(ndnsec), "cert-gen", "-s", identity, "-i", "rsa-issuer",
                                 "-S", not_before, "-r", str(request_path)], env=env,
                                timeout=120).stdout
        certificate_path = bootstrap / "ecdsa.cert"
        certificate_path.write_bytes(ecdsa_certificate)
        run([str(ndnsec), "cert-install", "-K", "-f", str(certificate_path)], env=env, timeout=60)
        certificates[identity] = {"rsa": rsa_certificate, "ecdsa": ecdsa_certificate}
    return certificates


def certificate_names(bootstrap: Path, key_name: str, ndnsec: Path) -> tuple[str, str]:
    """Return (certificate name, key prefix) of one key's default certificate."""
    import base64
    from ndn.encoding import Name, parse_data
    encoded = run([str(ndnsec), "cert-dump", "-k", key_name], env=pib_env(bootstrap),
                  timeout=60).stdout
    name, _, _, _ = parse_data(base64.b64decode(b"".join(encoded.split()), validate=True))
    certificate = Name.to_str(name)
    return certificate, Name.to_str(name[:-2])


def clone_home(bootstrap: Path, home: Path, keep: set[str], ndnsec: Path,
               default_identity: str) -> dict:
    """Copy the bootstrap credentials and drop private keys this node does not own."""
    (home / ".ndn").mkdir(parents=True, exist_ok=True)
    shutil.copytree(bootstrap / ".ndn", home / ".ndn", dirs_exist_ok=True)
    removed, kept = 0, 0
    with sqlite3.connect(home / ".ndn" / "pib.db") as connection:
        connection.execute("update tpmInfo set tpm_locator=?", ("tpm-file:",))
        rows = connection.execute(
            "select identities.identity, keys.key_name from identities "
            "join keys on keys.identity_id=identities.id").fetchall()
        connection.commit()
    key_directory = home / ".ndn" / "ndnsec-key-file"
    for identity_blob, key_name in rows:
        try:
            from ndn.encoding import Component, Name
            parts, _ = Name.decode(bytes(identity_blob))
            identity = "/" + "/".join(Component.to_str(item.tobytes()) for item in parts)
        except Exception:
            continue
        path = key_directory / (hashlib.sha256(bytes(key_name)).hexdigest() + ".privkey")
        if identity in keep:
            kept += 1
            continue
        if path.exists():
            path.unlink()
            removed += 1
    subprocess.run([str(ndnsec), "set-default", "-n", default_identity], env=pib_env(home),
                   check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=60)
    return {"home": str(home), "kept_private_keys": kept, "removed_private_keys": removed}


def wait_for_marker(process, log: Path, markers: tuple[str, ...], timeout: float) -> str:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        text = log.read_text(errors="replace") if log.exists() else ""
        for marker in markers:
            if marker in text:
                return marker
        if process.poll() is not None:
            raise RuntimeError(f"process exited {process.returncode} before {markers}: {log}")
        time.sleep(0.1)
    raise RuntimeError(f"timeout waiting for {markers}: {log}")


def wait_for_provider_ready(process, log: Path, statistics: Path, timeout: float) -> str:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        text = log.read_text(errors="replace") if log.exists() else ""
        if "NDNSF_DI_NATIVE_PROVIDER_READY" in text:
            return "log:NDNSF_DI_NATIVE_PROVIDER_READY"
        rows = statistics.read_text(errors="replace") if statistics.exists() else ""
        if "serve-ready" in rows:
            return "statistics:serve-ready"
        if process.poll() is not None:
            tail = "\n".join(text.splitlines()[-25:])
            raise RuntimeError(f"provider exited {process.returncode} before readiness; "
                               f"log tail:\n{tail}")
        time.sleep(0.2)
    raise RuntimeError(f"timeout waiting for provider readiness: {log}")


def provider_cpu_sets(count: int, slow_provider_index: int | None = None) -> list[list[int]]:
    """Keep the same core assignment while restricting one optional Provider to one CPU."""
    siblings: dict[tuple[int, int], list[int]] = {}
    for cpu in sorted(os.sched_getaffinity(0)):
        topology = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
        core = (int((topology / "physical_package_id").read_text()),
                int((topology / "core_id").read_text()))
        siblings.setdefault(core, []).append(cpu)
    cores = [group[:2] for group in siblings.values() if len(group) >= 2]
    if len(cores) < 2 * count:
        raise SystemExit(f"training requires {2 * count} physical cores with two allowed "
                         f"threads each, found {len(cores)}")
    assignments = [sorted(cores[i] + cores[i + 1]) for i in range(0, 2 * count, 2)]
    if slow_provider_index is not None:
        assignments[slow_provider_index] = assignments[slow_provider_index][:1]
    return assignments


def policy_text(controller: str, authority: str, user: str, providers: list[str], service: str,
                grant_services: tuple[str, ...] = ()) -> str:
    """Controller policy for this deployment.

    `grant_services` carries every additional service the probe's printed steps
    require.  The installed Provider's readiness gate needs provider permission
    for the served service *and* for the execution-lease service once it runs
    `--selection-provisioned`, and the requester reaches that lease service
    through the same policy; the maintained native deployment preparation
    (`Experiments/prepare-native-deployment.py`) grants it the same way.  Every
    Provider identity of a multi-Provider run gets its own provider policy.
    """
    provider_services = "\n  ".join([service, PROBE_SERVICE_PROBE, *grant_services])
    user_services = "\n  ".join([service, PROBE_SERVICE_PROBE, AUTHORITY_SERVICE,
                                 *grant_services])
    provider_policies = "".join(
        f" provider-policy\n {{\n  for {provider}\n  allow {{ {provider_services} }}\n }}\n"
        for provider in providers)
    return (
        f"name {controller}/NDNSF/ControllerPolicy/v1\n\n"
        "provider-policies\n{\n"
        f" provider-policy\n {{\n  for {authority}\n  allow {{ {AUTHORITY_SERVICE} }}\n }}\n"
        f"{provider_policies}"
        "}\n\n"
        "user-policies\n{\n"
        f" user-policy\n {{\n  for {user}\n  allow {{ {user_services} }}\n }}\n"
        "}\n")


def compact_qwen_rows(path: Path, rows: int, features: int) -> list[tuple[memoryview, memoryview]]:
    """Check both NDITB001 members against the assigned path and the fixed recipe geometry."""
    prefix = f"ndnsf-di-training-shard-f32le-v2/{path.parent.name}/{path.stem}/"
    matrices = []
    with path.open("rb") as stream:
        if stream.read(12) != b"NDITB001" + struct.pack("<I", 2):
            raise SystemExit(f"invalid compact Qwen shard prefix: {path}")
        for field, width in (("features", features), ("labels", 4)):
            name = (prefix + field).encode()
            stride = 4 * width
            size = rows * stride
            header = (struct.pack("<I", len(name)) + name +
                      struct.pack("<IIqqQ", 1, 2, rows, width, size))
            if stream.read(len(header)) != header:
                raise SystemExit(f"invalid compact Qwen shard {field} header: {path}")
            payload = memoryview(stream.read(size))
            if len(payload) != size:
                raise SystemExit(f"truncated compact Qwen shard {field}: {path}")
            matrices.append([payload[i:i + stride] for i in range(0, size, stride)])
        if stream.read(1):
            raise SystemExit(f"trailing bytes in compact Qwen shard: {path}")
    return list(zip(*matrices))


def qwen_global_batch(recipe: dict, manifest: dict | None = None) -> int:
    """Only the two-block recipe can combine two eight-row groups per update."""
    batch = recipe.get("global_batch", 8)
    steps = recipe.get("steps")
    if type(batch) is not int or batch not in (8, 16):
        raise SystemExit("invalid Qwen global_batch")
    if batch == 16 and (recipe.get("schema") != "qwen-two-block-lora-v1" or
                        type(steps) is not int or steps != 16):
        raise SystemExit("global_batch 16 requires a 16-step two-block Qwen recipe")
    if manifest is not None:
        prepared = manifest.get("global_batch", 8)
        if type(prepared) is not int or prepared != batch:
            raise SystemExit("prepared Qwen global_batch differs from recipe.json")
    return batch


def qwen_role_widths(record: dict, batch: int, providers: int) -> list[int]:
    """Return each role's share of one input group, in sealed role order."""
    if "partition" not in record and "role_batch_rows" not in record:
        return [batch // providers] * providers
    kind = record.get("partition")
    widths = record.get("role_batch_rows")
    expected = [1, 2, 2, 3] if kind == "unequal" else [2] * 4
    if (kind not in ("mild", "severe", "unequal") or providers != 4 or batch != 8 or
            widths != expected or any(type(w) is not int for w in widths)):
        raise SystemExit("invalid Qwen partition or role batch widths")
    return widths


def qwen_lookahead_roles(record: dict) -> list[int]:
    if "lookahead_roles" not in record:
        return []
    roles = record["lookahead_roles"]
    if (not isinstance(roles, list) or not roles or
            any(type(i) is not int or not 1 <= i < 4 for i in roles) or
            roles != sorted(set(roles))):
        raise SystemExit("invalid Qwen lookahead roles")
    return roles


def check_qwen_recipe(recipe: dict, mode: str, providers: int, rounds: int) -> tuple[int, int]:
    """Resolve the number of DP commits or federated rounds before staging any inputs."""
    steps = recipe.get("steps")
    if type(steps) is not int or steps < 2:
        raise SystemExit("Qwen recipe.json must specify at least two integer steps")
    if qwen_lookahead_roles(recipe) and (mode != "fedavg" or type(rounds) is not int or rounds < 2):
        raise SystemExit("Qwen lookahead requires multiple FedAvg rounds")
    if "partition" in recipe or "role_batch_rows" in recipe:
        if mode != "fedavg" or recipe.get("local_steps") != 32:
            raise SystemExit("Qwen partition study requires one federated round")
        qwen_role_widths(recipe, 8, providers)
    if "optimizer" not in recipe:
        if mode != "sync-dp" or any(k in recipe for k in ("mode", "local_steps", "rounds")):
            raise SystemExit("Qwen AdamW requires sync-dp")
        return steps, 0
    local = recipe.get("local_steps")
    adaptive = recipe["optimizer"] == "local-adamw"
    if adaptive and (mode != "fedavg" or recipe.get("adam_epsilon") != 1e-4 or
                     "lookahead_roles" in recipe or "partition" in recipe):
        raise SystemExit("local AdamW requires balanced synchronous FedAvg and epsilon 1e-4")
    if (recipe["optimizer"] not in ("sgd", "local-adamw") or
            recipe.get("schema") != "qwen-two-block-lora-v1" or
            recipe.get("mode") != mode or providers != 4 or steps != 32 or
            (not adaptive and "adam_epsilon" in recipe) or
            any(key in recipe for key in ("global_batch", "optimizer_digest")) or
            type(local) is not int or local <= 0 or steps % local or
            type(recipe.get("rounds")) is not int):
        raise SystemExit("invalid Qwen local update recipe")
    sources = recipe.get("shards")
    if (not isinstance(sources, list) or len(sources) != 2 or
            any(not isinstance(rows, list) or len(rows) != 4 * steps for rows in sources)):
        raise SystemExit("invalid Qwen source shards")
    if mode == "sync-dp" and local == 1 and recipe["rounds"] == 0:
        return steps, 0
    if mode == "fedavg" and type(rounds) is int and recipe["rounds"] == rounds == steps // local:
        return 0, rounds
    raise SystemExit("Qwen round count disagrees with the input groups")


def check_qwen_ranges(recipe: dict, manifest: dict) -> None:
    """Check the sealed roles against the 32 original groups before moving any shard."""
    local = recipe["local_steps"]
    default_width = manifest["geometry"]["batch_rows"]
    if len(manifest["roles"]) != 4 or type(default_width) is not int or default_width != 2:
        raise SystemExit("wrong Qwen role count or batch width")
    if (("adam_epsilon" in manifest) != ("adam_epsilon" in recipe) or
            manifest.get("adam_epsilon") != recipe.get("adam_epsilon")):
        raise SystemExit("prepared Qwen epsilon differs from recipe")
    widths = qwen_role_widths(recipe, 8, 4)
    if qwen_lookahead_roles(manifest) != qwen_lookahead_roles(recipe):
        raise SystemExit("prepared Qwen lookahead roles differ from recipe")
    if (manifest.get("partition") != recipe.get("partition") or
            qwen_role_widths(manifest, 8, 4) != widths):
        raise SystemExit("prepared Qwen partition differs from recipe")
    for role, width in zip(manifest["roles"], widths):
        ranges = role["step_ranges"]
        if (type(role["shard"]["rows"]) is not int or role["shard"]["rows"] != 32 * width or
                len(ranges) != 32 // local or
                any(type(r.get("begin")) is not int or type(r.get("count")) is not int or
                    r["begin"] != i * local * width or r["count"] != local * width
                    for i, r in enumerate(ranges))):
            raise SystemExit("Qwen ranges must cover each local batch exactly once")


def audit_qwen_batches(recipe: dict, paths: list[Path], compact_shards: bool = False) -> list[str]:
    """Check each prepared global batch against the input recipe before starting actors."""
    two_blocks = recipe["schema"] == "qwen-two-block-lora-v1"
    features = {"qwen-down-lora-v1": 4096, "qwen-up-down-lora-v1": 5120,
                "qwen-two-block-lora-v1": 64 * 1024 + 1}.get(recipe["schema"])
    if features is None:
        raise SystemExit("unknown Qwen batch layout")
    batch = qwen_global_batch(recipe)
    if compact_shards and not two_blocks:
        raise SystemExit("--compact-shards requires the two-block Qwen recipe")
    sources = recipe.get("shards")
    if (not isinstance(sources, list) or len(sources) != batch // 4 or
            any(not isinstance(rows, list) or len(rows) != 4 * recipe["steps"]
                for rows in sources)):
        raise SystemExit("invalid Qwen source shards")
    if len(paths) not in (1, 2, 4):
        raise SystemExit("invalid Qwen replica count")
    widths = qwen_role_widths(recipe, batch, len(paths))
    if compact_shards:
        shards = [compact_qwen_rows(path, recipe["steps"] * width, features)
                  for path, width in zip(paths, widths)]
    else:
        shards = [json.loads(path.read_bytes())["samples"] for path in paths]
    if any(len(rows) != recipe["steps"] * width for rows, width in zip(shards, widths)):
        raise SystemExit("prepared Qwen shard length differs from the global batch schedule")
    wire = struct.Struct(f"<{features + 4}f")
    digests = []
    for step in range(recipe["steps"]):
        actual = [row for rows, width in zip(shards, widths)
                  for row in rows[step * width:(step + 1) * width]]
        expected = [row for rows in sources for row in rows[step * 4:step * 4 + 4]]
        digest = hashlib.sha256()
        for sample, source in zip(actual, expected):
            if (len(source["x"]) != features or source["label"] not in range(4) or
                    (not compact_shards and (len(sample["features"]) != features or
                                             len(sample["labels"]) != 4))):
                raise SystemExit(f"invalid Qwen batch layout at step {step + 1}")
            if two_blocks:
                values = source["x"]
                length = values[-1]
                if (type(length) not in (int, float) or not 1 <= length <= 64 or
                        int(length) != length or any(values[int(length) * 1024:-1]) or
                        not all(map(math.isfinite, values))):
                    raise SystemExit(f"invalid Qwen two-block feature at step {step + 1}")
            label = [int(i == source["label"]) for i in range(4)]
            packed = (b"".join(sample) if compact_shards else
                      wire.pack(*sample["features"], *sample["labels"]))
            if packed != wire.pack(*source["x"], *label):
                raise SystemExit(f"prepared Qwen batch differs from recipe at step {step + 1}")
            digest.update(packed)
        digests.append("sha256:" + digest.hexdigest())
    return digests


def distribute_shards(probe_root: Path, manifest: dict, providers: list[str],
                      directories: list[Path], arguments: dict[int, list[str]],
                      verify_repeat: int) -> list[Path]:
    """Move the prepared files once, before any actor or fault injection starts."""
    staging = probe_root / "shards"
    roles = manifest["roles"]
    if (len(roles) != len(providers) or set(arguments) != set(range(len(providers))) or
            manifest["shard"] != roles[0]["shard"]):
        raise SystemExit("prepared shard roles do not match the deployment")
    assignments = []
    for index, role in enumerate(roles):
        args = arguments[index]
        configs = [Path(value) for flag, value in zip(args, args[1:])
                   if flag == "--training-config"]
        config_path = Path(role["training_config"])
        if (role["role_index"] != index or role["provider_identity"] != providers[index] or
                configs != [config_path] or config_path.parent != probe_root or
                config_path.resolve() != config_path):
            raise SystemExit(f"unexpected training configuration for role {index}")
        config = json.loads(config_path.read_text())
        if (manifest.get("dataset") == "qwen" and
                (manifest["layout_steps"] or manifest["layout_rounds"]) * verify_repeat >
                config["decision_max_records"]):
            raise SystemExit(f"Qwen updates exceed decision_max_records for role {index}")
        shard = role["shard"]
        source = Path(shard["path"])
        identity = {key: shard[key] for key in ("id", "version", "digest")}
        permissions = config["shard_permissions"]
        if (Path(config["shard_root"]) != staging or len(permissions) != 1 or
                permissions[0]["shards"] != [identity] or source.parent.parent != staging or
                source.parent.name != shard["id"] or source.name != shard["version"] + ".shard" or
                source.resolve() != source or not source.is_file() or
                file_digest(source) != shard["digest"]):
            raise SystemExit(f"unexpected shard mapping for role {index}")
        assignments.append((source, config_path, config))
    files = {source for source, _, _ in assignments}
    if (len(files) != len(roles) or len({p.parent for p in files}) != len(roles) or
            set(staging.rglob("*")) != files | {p.parent for p in files}):
        raise SystemExit("unassigned or duplicate training shard in the preparation directory")

    local_files = []
    for index, (source, config_path, config) in enumerate(assignments):
        local_root = directories[index] / "shards"
        local_root.mkdir(mode=0o700)
        local = local_root / source.parent.name / source.name
        source.parent.rename(local.parent)
        local.chmod(0o400)
        config["shard_root"] = str(local_root)
        write_json(config_path, config, 0o600)
        roles[index]["shard"]["path"] = str(local)
        local_files.append(local)
    staging.rmdir()
    manifest["shard"] = roles[0]["shard"]
    write_json(probe_root / "probe-manifest.json", manifest, 0o600)
    return local_files


def check_qwen_round(probe_root: Path, training: dict, evaluation: dict,
                     optimizer: str = "adamw") -> None:
    """Bind both probe reports to this round before the next result replaces it."""
    for receipt in (training, evaluation):
        checks = [line for line in receipt["checks"] if line.startswith("CHECK ")]
        reports = [line for line in receipt["checks"] if line.startswith("REPORT ")]
        total = len(checks)
        if (receipt["timeout"] or not total or not all(line.endswith(" PASS") for line in checks) or
                reports != [f"REPORT total={total} passed={total} failed=0 first_failure=none"]):
            raise RuntimeError(f"incomplete Qwen {receipt['command'][1]} report")
    wire = (probe_root / "result/training-result.bin").read_bytes()
    result = json.loads(wire)
    if optimizer in ("sgd", "local-adamw"):
        if any("optimizer_digest" in r for r in (result, training, evaluation)):
            raise RuntimeError("Qwen result has no persistent optimizer state in this mode")
    elif optimizer != "adamw" or not result.get("optimizer_digest"):
        raise RuntimeError("Qwen AdamW requires an optimizer digest")
    if (not training.get("training_request_id") or not training.get("parameter_digest") or
            training.get("training_us", 0) <= 0 or
            result["request_id"] != training["training_request_id"] or
            digest_bytes(wire) != training.get("result_digest") or
            result["parameter_digest"] != training["parameter_digest"] or
            result["parameter_digest"] != evaluation.get("parameter_digest")):
        raise RuntimeError(f"Qwen result or evaluation mismatch in round {training['round']}")
    if optimizer == "adamw":
        training["optimizer_digest"] = result["optimizer_digest"]


def finish_gradient_trace(trace: dict, path: Path) -> None:
    """Require a bounded Forwarder log through the router's normal shutdown."""
    size = path.stat().st_size
    trace.update(bytes=size, sha256=file_digest(path))
    with path.open("rb") as stream:
        forwarding = any(b"onIncomingInterest in=" in line for line in stream)
        stream.seek(max(0, size - 65536))
        tail = stream.read()
    trace["complete"] = (trace["exit"] == 0 and not trace["forced"] and
                         size < trace["maxBytes"] and forwarding and
                         b"Caught signal 15 " in tail and tail.endswith(b"\n"))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", type=Path, default=Path("/usr/local"))
    parser.add_argument("--work-root", type=Path, required=True)
    network = parser.add_mutually_exclusive_group()
    network.add_argument("--topology", type=Path,
                         default=ROOT / "Experiments/Topology/qwen-cpu-star.conf")
    network.add_argument("--sites", choices=("fast", "constrained"),
                         help="run four fixed Qwen Providers at two simulated sites, with "
                              "a 1000 Mbps/0.05 ms or 100 Mbps/2 ms one-way link")
    parser.add_argument("--namespace", default="/example/hello")
    parser.add_argument("--service", default=PROBE_SERVICE)
    parser.add_argument("--steps", type=int,
                        help="DP updates (synthetic default 4, Qwen reads recipe.json)")
    parser.add_argument("--hierarchical", action="store_true",
                        help="reduce gradients or sample-weighted FedAvg updates in two pairs")
    parser.add_argument("--binary-optimizer-digest", action="store_true",
                        help="use FP32 moment digests for hierarchical Qwen READY messages")
    parser.add_argument("--compact-shards", action="store_true",
                        help="prepare binary FP32 shards for the two-block Qwen recipe")
    parser.add_argument("--mode", choices=("sync-dp", "fedavg"), default="sync-dp",
                        help="training replica mode of the sealed plan the probe submits")
    parser.add_argument("--rounds", type=int, default=3,
                        help="FedAvg round count; ignored for --mode sync-dp")
    parser.add_argument("--adamw-resume", action="store_true",
                        help="run four full-parameter DP-2 AdamW steps and resume from "
                             "step two in a separate Requester process in each round")
    parser.add_argument("--check-cli", action="store_true",
                        help="compare the installed DI_NativeRequester and SDK on DP-1")
    parser.add_argument("--providers", type=int, default=1,
                        help="number of installed Providers (logical training roles) to start; "
                             "each gets its own identity, credentials and training configuration")
    parser.add_argument("--slow-provider-index", type=int,
                        help="pin this zero-based Qwen FedAvg Provider to its first logical "
                             "CPU and use one ONNX thread, keeping the other assignments fixed")
    parser.add_argument("--placement", choices=("dynamic", "fixed"),
                        help="training placement control: dynamic lets the planner search; "
                             "fixed pins each logical role to its own Provider identity")
    parser.add_argument("--run-for-ms", type=int, default=900000)
    parser.add_argument("--startup-timeout", type=float, default=120.0)
    parser.add_argument("--verify-timeout", type=float, default=900.0)
    parser.add_argument("--keep-work-root", action="store_true")
    parser.add_argument("--actor-log", default="*=NONE",
                        help="NDN_LOG for the Provider and the probe (diagnostics only)")
    parser.add_argument("--gradient-trace", choices=("on", "off"),
                        help="trace one four-Provider Qwen run with router CS on or off "
                             "(use --actor-log '*=INFO' and --keep-work-root to retain evidence)")
    parser.add_argument("--actor-env", action="append", default=[], metavar="NAME=VALUE",
                        help="extra environment variable for every started node "
                             "(diagnostics only, e.g. NDNSF_TIMELINE_TRACE=1)")
    parser.add_argument("--no-hide-source-tree", action="store_true")
    parser.add_argument("--dataset", choices=("synthetic", "digits", "qwen"), default="synthetic",
                        help="synthetic fixture, UCI digits or frozen Qwen3-0.6B-INT4 LoRA")
    parser.add_argument("--data-dir", type=Path, default=None,
                        help="UCI tables for digits or the prepared Qwen recipe, graphs and rows")
    parser.add_argument("--scenario",
                        choices=("normal", "cancel", "missing-member",
                                 "unauthorized-shard", "inference-only-provider"),
                        default="normal",
                        help="failure scenario: normal runs the full acceptance checks; "
                             "the others inject one failure or cancellation and then check "
                             "that ordinary inference still succeeds (synthetic fixture)")
    parser.add_argument("--cancel-after-ms", type=int, default=1000,
                        help="delay between submitting the training request and cancelling "
                             "it in the cancel scenario")
    parser.add_argument("--check-progress", action="store_true",
                        help="sample the public training progress view and check it against "
                             "the committed version; off by default to keep the recorded "
                             "normal check counts unchanged")
    parser.add_argument("--verify-repeat", type=int, default=1,
                        help="run the verifier this many times on the same deployment and "
                             "work root: round 1 is the cold round and later rounds are warm "
                             "rounds that reuse read-only material with fresh requests")
    args = parser.parse_args(argv)
    if args.placement is None:
        args.placement = "fixed" if args.sites else "dynamic"
    if args.slow_provider_index is not None and (
            args.providers != 4 or not 0 <= args.slow_provider_index < args.providers or
            args.dataset != "qwen" or args.mode != "fedavg" or args.scenario != "normal" or
            args.placement != "fixed"):
        raise SystemExit("--slow-provider-index needs index 0..3 and a normal four-Provider "
                         "Qwen FedAvg run with fixed placement")
    if args.compact_shards and args.dataset != "qwen":
        raise SystemExit("--compact-shards requires --dataset qwen")
    if args.binary_optimizer_digest and (
            args.dataset != "qwen" or not args.hierarchical or args.mode != "sync-dp"):
        raise SystemExit("--binary-optimizer-digest requires hierarchical Qwen AdamW")
    if args.hierarchical and (
            args.providers != 4 or args.dataset == "digits" or args.scenario != "normal"):
        raise SystemExit("--hierarchical requires four synthetic or Qwen Providers in a normal run")
    if args.sites:
        if args.dataset != "qwen" or args.providers != 4 or args.placement == "dynamic":
            raise SystemExit("--sites requires --dataset qwen --providers 4 and fixed placement")
        args.topology = ROOT / "Experiments/Topology" / f"qwen-cpu-sites-{args.sites}.conf"
    actor_env: dict[str, str] = {}
    for item in args.actor_env:
        name, separator, value = item.partition("=")
        if not separator or not name:
            raise SystemExit(f"--actor-env expects NAME=VALUE, got: {item}")
        actor_env[name] = value

    if args.gradient_trace:
        if args.mode != "sync-dp":
            raise SystemExit("--gradient-trace requires synchronous DP")
        if args.dataset != "qwen" or args.providers != 4 or args.verify_repeat != 1:
            raise SystemExit("--gradient-trace requires --dataset qwen --providers 4 --verify-repeat 1")
        if (actor_env.setdefault("NDNSF_DI_RUNTIME_TIMING", "1") != "1" or
                args.actor_log == "*=NONE" or actor_env.get("NDN_LOG") == "*=NONE"):
            raise SystemExit("--gradient-trace needs --actor-log '*=INFO' and NDNSF_DI_RUNTIME_TIMING=1")
        for tool in ("infoedit", "prlimit"):
            if not shutil.which(tool):
                raise SystemExit(f"--gradient-trace requires {tool} on PATH")

    if os.geteuid() != 0:
        raise SystemExit("MiniNDN requires root; run this launcher with sudo -E")
    prefix = args.prefix.resolve()
    probe = prefix / "libexec/ndnsf-tests/di-training-probe"
    provider_binary = prefix / "bin/di-native-provider"
    controller_binary = prefix / "bin/App_ServiceController"
    authority_binary = prefix / "bin/DI_NativeArtifactAuthority"
    requester_binary = prefix / "bin/DI_NativeRequester"
    binaries = [probe, provider_binary, controller_binary, authority_binary]
    if args.check_cli:
        binaries.append(requester_binary)
    for binary in binaries:
        if not binary.is_file() or not os.access(binary, os.X_OK):
            raise SystemExit(f"installed executable missing: {binary}")
    ndnsec = Path("/usr/local/bin/ndnsec")
    topology = args.topology.resolve()
    if not topology.is_file():
        raise SystemExit(f"topology is missing: {topology}")

    namespace = args.namespace.rstrip("/")
    controller = namespace + "/controller"
    authority = namespace + "/authority"
    user = namespace + "/user"
    provider = namespace + "/provider"
    group = namespace + "/group"
    service = args.service
    if not 1 <= args.providers <= 4:
        raise SystemExit("--providers must be between 1 and 4 (the star topology has four "
                         "Provider nodes)")
    if args.mode == "fedavg" and args.providers < 2:
        raise SystemExit("--mode fedavg needs at least two Providers (one per federated role)")
    if args.steps is None and args.dataset != "qwen":
        args.steps = 4
    if args.adamw_resume or args.check_cli:
        if args.dataset != "synthetic" or args.mode != "sync-dp" or args.scenario != "normal":
            raise SystemExit("AdamW and CLI checks require normal synthetic sync-dp")
        if args.adamw_resume and (args.providers != 2 or args.steps != 4):
            raise SystemExit("--adamw-resume requires --providers 2 --steps 4")
        if args.check_cli and (args.providers != 1 or args.verify_repeat != 1 or
                               args.placement != "dynamic"):
            raise SystemExit("--check-cli requires one dynamic DP-1 round")
        args.check_progress = True
    raw_inputs = None
    if args.dataset != "synthetic":
        if args.data_dir is None or not args.data_dir.is_dir():
            raise SystemExit(f"--dataset {args.dataset} requires --data-dir")
        raw_inputs = args.data_dir.resolve()
        dataset_files = (("optdigits.tra", "optdigits.tes") if args.dataset == "digits" else
                         ("recipe.json", "train.onnx", "predict.onnx"))
        for name in dataset_files:
            source = raw_inputs / name
            if not source.is_file() or source.resolve() != source:
                raise SystemExit(f"expected a regular file inside the dataset directory: {source}")
    if args.dataset == "digits":
        if args.providers != 2:
            raise SystemExit("--dataset digits fixes the DP-2 and FedAvg-2 layouts: --providers 2")
        # The recipe fixes the workload: DP-2 runs 30 global steps and FedAvg-2
        # runs 3 rounds. Pin the recorded values to the recipe rather than the
        # synthetic defaults so the evidence names the actual workload.
        args.steps = 30
        args.rounds = 3
    elif args.dataset == "qwen":
        if args.no_hide_source_tree:
            raise SystemExit("Qwen actors must not see the routing corpus in the source tree")
        if args.providers not in (1, 2, 4) or args.scenario != "normal":
            raise SystemExit("--dataset qwen requires a normal run with 1, 2 or 4 Providers")
        recipe_wire = (raw_inputs / "recipe.json").read_bytes()
        recipe_digest = digest_bytes(recipe_wire)
        recipe = json.loads(recipe_wire)
        del recipe_wire
        if not isinstance(recipe, dict):
            raise SystemExit("invalid Qwen recipe.json")
        steps, args.rounds = check_qwen_recipe(recipe, args.mode, args.providers, args.rounds)
        if args.hierarchical and "lookahead_roles" in recipe:
            raise SystemExit("Qwen lookahead requires flat FedAvg")
        if args.hierarchical and recipe.get("optimizer") == "local-adamw":
            raise SystemExit("Qwen local AdamW requires flat FedAvg")
        if args.binary_optimizer_digest and recipe.get("optimizer") == "sgd":
            raise SystemExit("stateless Qwen SGD cannot use --binary-optimizer-digest")
        if args.compact_shards and recipe.get("schema") != "qwen-two-block-lora-v1":
            raise SystemExit("--compact-shards requires the two-block Qwen recipe")
        if args.steps is not None and (args.mode == "fedavg" or args.steps != steps):
            raise SystemExit("--steps differs from the prepared Qwen recipe")
        args.steps = steps
    if args.verify_repeat < 1:
        raise SystemExit("--verify-repeat must be at least 1")
    if args.cancel_after_ms <= 0:
        raise SystemExit("--cancel-after-ms must be positive")
    if args.scenario != "normal":
        if args.dataset != "synthetic":
            raise SystemExit("--scenario is only supported for --dataset synthetic")
        if args.verify_repeat != 1:
            raise SystemExit("--scenario and --verify-repeat are mutually exclusive")
        if args.scenario == "missing-member":
            if args.mode != "fedavg" or args.providers < 2:
                raise SystemExit("--scenario missing-member needs --mode fedavg with at least "
                                 "two Providers")
        if args.scenario == "unauthorized-shard":
            if args.providers < 2:
                raise SystemExit("--scenario unauthorized-shard needs at least two Providers")
            args.placement = "fixed"
        if args.scenario == "inference-only-provider":
            if args.providers < 2:
                raise SystemExit("--scenario inference-only-provider needs at least two "
                                 "Providers")
            args.placement = "fixed"
    # One identity per logical training role. A single Provider keeps the
    # original identity, directory and node names unchanged.
    providers = [provider] if args.providers == 1 else [f"{provider}{index}"
                                                        for index in range(args.providers)]
    provider_nodes = [f"provider{index}" for index in range(args.providers)]
    taskset = shutil.which("taskset")
    if taskset is None:
        raise SystemExit("training Provider CPU binding requires taskset from util-linux")
    cpu_sets = provider_cpu_sets(args.providers, args.slow_provider_index)

    work = args.work_root.resolve()
    if raw_inputs is not None and (work == raw_inputs or raw_inputs in work.parents):
        raise SystemExit("--work-root must be outside the dataset directory hidden from actors")
    if args.work_root.is_symlink() or (work.exists() and any(work.iterdir())):
        raise SystemExit("training requires a fresh work root for isolated keys and cold caches")
    work.mkdir(parents=True, exist_ok=True, mode=0o700)
    probe_root = work / "probe"
    evidence = work / "evidence"
    evidence.mkdir(parents=True, exist_ok=True)
    bootstrap = work / "bootstrap"
    authority_dir = work / "authority"
    requester_dir = work / "requester"
    provider_dirs = ([work / "provider"] if args.providers == 1
                     else [work / f"provider{index}" for index in range(args.providers)])
    for directory in (authority_dir, requester_dir, *provider_dirs):
        directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    homes = {node: work / "homes" / node
             for node in ("router", "requester", *provider_nodes)}

    record: dict = {"schema": "ndnsf-di-installed-training-minindn-v1",
                    "prefix": str(prefix), "work_root": str(work),
                    "topology": str(topology), "topology_sha256": digest_bytes(topology.read_bytes()),
                    "namespace": namespace, "service": service, "steps": args.steps,
                    "mode": args.mode, "rounds": args.rounds,
                    "adamw_resume": args.adamw_resume, "check_cli": args.check_cli,
                    "providers": args.providers, "placement": args.placement,
                    "dataset": args.dataset,
                    "data_dir": str(args.data_dir.resolve()) if args.data_dir else None,
                    "scenario": args.scenario,
                    "cancel_after_ms": args.cancel_after_ms,
                    "verify_repeat": args.verify_repeat,
                    "identities": {"controller": controller, "authority": authority,
                                   "requester": user, "provider": provider,
                                   "providers": providers, "group": group},
                    "phases": {}}
    if args.slow_provider_index is not None:
        record["slow_provider_index"] = args.slow_provider_index
    if args.sites:
        record["sites"] = args.sites
    if args.hierarchical:
        record["hierarchical"] = True
    if args.compact_shards:
        record["compact_shards"] = True
    record["diagnostics"] = {"actor_log": args.actor_log, "actor_env": dict(actor_env)}
    artifacts = binaries + [prefix / "lib" / name for name in
                            ("libndnsf-distributed-inference.so", "libndn-service-framework.so")]
    record["binaryDigests"] = {item.name: file_digest(item) for item in artifacts}

    # 1. Probe material (no actors required; its digests bind the deployment configuration).
    started = time.monotonic()
    deployment_started = started
    prepare_command = [str(probe), "prepare", "--work-root", str(probe_root),
                       "--requester-identity", user]
    for identity in providers:
        prepare_command += ["--provider-identity", identity]
    if args.mode == "fedavg":
        prepare_command += ["--mode", "fedavg", "--rounds", str(args.rounds)]
    elif args.providers > 1:
        prepare_command += ["--steps", str(args.steps)]
    if args.adamw_resume:
        prepare_command += ["--adamw-resume"]
    if raw_inputs is not None:
        prepare_command += ["--dataset", args.dataset, "--data-dir", str(raw_inputs)]
    if args.hierarchical:
        prepare_command += ["--hierarchical"]
    if args.compact_shards:
        prepare_command += ["--compact-shards"]
    prepared = run(prepare_command, cwd=work, timeout=600)
    prepare_text = prepared.stdout.decode(errors="replace")
    (evidence / "probe-prepare.log").write_text(prepare_text, encoding="utf-8")
    record["phases"]["prepare"] = {
        "seconds": round(time.monotonic() - started, 3),
        "exit": prepared.returncode,
        "command": prepare_command,
        "lines": [line for line in prepare_text.splitlines()
                  if line.startswith(("RECIPE_DIGEST", "BASE_SHA256",
                                      "PROGRAM_DIGEST", "LAYOUT_DIGEST", "INITIALIZER_DIGEST",
                                      "FROZEN_BASE_DIGEST", "TRAINING_SOURCE_DIGEST",
                                      "TRAINING_GRAPH_DIGEST", "PREDICTION_SOURCE_DIGEST",
                                      "PREDICTION_GRAPH_DIGEST", "SHARD", "SUPPORTED_STEPS",
                                      "REPLICAS", "LAYOUT_STEPS", "MODE", "LAYOUT_ROUNDS",
                                      "SUPPORTED_ROUNDS",
                                      "PROVIDER_ARG", "PROVIDER_ROLE", "PROVIDER_NOTE",
                                      "CONTROLLER_GRANT_SERVICE",
                                      "CONTROLLER_NOTE", "VERIFY_COMMAND"))],
    }
    if prepared.returncode != 0:
        raise SystemExit("di-training-probe prepare failed: " + prepared.stderr.decode(errors="replace"))

    # Every additional service the probe's own printed steps require in the
    # Controller policy.  The probe prints it from the installed execution-lease
    # service constant, so this deployment never restates the name.
    grant_services: list[str] = []
    for line in prepare_text.splitlines():
        if line.startswith("CONTROLLER_GRANT_SERVICE "):
            name = line[len("CONTROLLER_GRANT_SERVICE "):].strip()
            if name and name not in grant_services:
                grant_services.append(name)

    # The probe prints the Provider arguments it knows the training path needs:
    # shared flags once, and one line per Provider identity when a work root
    # serves several roles.
    shared_provider_arguments: list[str] = []
    role_provider_arguments: dict[int, list[str]] = {}
    role_provider_identities: dict[int, str] = {}
    for line in prepare_text.splitlines():
        if line.startswith("PROVIDER_ARG_ROLE "):
            tokens = shlex.split(line[len("PROVIDER_ARG_ROLE "):])
            if len(tokens) < 3:
                raise SystemExit(f"malformed PROVIDER_ARG_ROLE line: {line}")
            role = int(tokens[0])
            if role in role_provider_identities:
                raise SystemExit(f"duplicate probe assignment for role {role}")
            role_provider_identities[role] = tokens[1]
            role_provider_arguments[role] = tokens[2:]
            continue
        if not line.startswith("PROVIDER_ARG "):
            continue
        tokens = shlex.split(line[len("PROVIDER_ARG "):])
        if not tokens:
            continue
        option = tokens[0]
        if option in ("--config", "--serve", "--selection-provisioned"):
            continue  # --config selects this mode; it already implies serve + provisioned
        if option == "--selection-offer-key-file":
            continue  # deployment-owned credential, supplied below
        shared_provider_arguments.append(option)
        if len(tokens) > 1:
            shared_provider_arguments.append(tokens[1])
    if role_provider_arguments:
        for role, identity in role_provider_identities.items():
            if not 0 <= role < len(providers) or identity != providers[role]:
                raise SystemExit(f"unexpected probe role {role} for {identity}")
        if sorted(role_provider_arguments) != list(range(args.providers)):
            raise SystemExit("probe printed one argument line per role: "
                             f"{sorted(role_provider_arguments)}")
        per_role_arguments = {role: shared_provider_arguments + role_provider_arguments[role]
                              for role in role_provider_arguments}
    else:
        per_role_arguments = {0: list(shared_provider_arguments)}
    manifest = json.loads((probe_root / "probe-manifest.json").read_text())
    if manifest.get("hierarchical", False) is not args.hierarchical:
        raise SystemExit("prepared aggregation differs from requested layout")
    if manifest.get("compact_shards", False) is not args.compact_shards:
        raise SystemExit("prepared shard encoding differs from requested layout")
    if args.dataset == "qwen":
        if (manifest.get("dataset") != "qwen" or manifest.get("replicas") != args.providers or
                manifest.get("layout_steps") != args.steps or
                manifest.get("layout_rounds") != args.rounds or manifest.get("mode") != args.mode or
                manifest.get("optimizer") != recipe.get("optimizer") or
                manifest.get("learning_rate") != recipe["learning_rate"] or
                manifest.get("local_steps") != recipe.get("local_steps") or
                manifest.get("recipe_schema", "qwen-down-lora-v1") != recipe["schema"] or
                manifest.get("recipe_digest") != recipe_digest):
            raise SystemExit("prepared Qwen manifest differs from recipe.json")
        record["global_batch"] = qwen_global_batch(recipe, manifest)
        record["optimizer"] = recipe.get("optimizer", "adamw")
        record["learning_rate"] = recipe["learning_rate"]
        if "local_steps" in recipe:
            check_qwen_ranges(recipe, manifest)
            record["local_steps"] = recipe["local_steps"]
            if "adam_epsilon" in recipe:
                record["adam_epsilon"] = recipe["adam_epsilon"]
            if "lookahead_roles" in recipe:
                record["lookahead_roles"] = recipe["lookahead_roles"]
            if "partition" in recipe:
                record["partition"] = recipe["partition"]
                record["role_batch_rows"] = recipe["role_batch_rows"]
    local_shards = distribute_shards(probe_root, manifest, providers, provider_dirs,
                                     per_role_arguments, args.verify_repeat)
    if args.dataset == "qwen":
        record["phases"]["prepare"]["globalBatchDigests"] = audit_qwen_batches(
            recipe, local_shards, args.compact_shards)
        del recipe
    record["shard_isolation"] = {
        "provider_files": dict(zip(provider_nodes, map(str, local_shards))),
        "hidden_raw_tables": str(raw_inputs) if raw_inputs else None,
    }
    train_catalog = json.loads(Path(manifest["training_catalog"]).read_text())
    predict_catalog = json.loads(Path(manifest["prediction_catalog"]).read_text())
    manifest_digests = [train_catalog["source"]["model_manifest_digest"],
                        predict_catalog["source"]["model_manifest_digest"]]
    # The deployment admits exactly the budgets the probe's own catalogs declare.
    max_source_bytes = max(catalog["recipe"]["max_source_bytes"]
                           for catalog in (train_catalog, predict_catalog))
    max_assembled_bytes = max(catalog["recipe"]["max_assembled_bytes"]
                              for catalog in (train_catalog, predict_catalog))

    # The unauthorized-shard scenario rewrites the second Provider's local
    # training grant so it authorizes role 0's shard identity instead of its own.
    # Its offer is still a valid training offer, but it does not authorize the
    # shard the sealed plan assigns to trainer-1.
    if args.scenario == "unauthorized-shard":
        role0_config = json.loads((probe_root / "provider-training-0.json").read_text())
        role1_config_path = probe_root / "provider-training-1.json"
        role1_config = json.loads(role1_config_path.read_text())
        role0_shards = role0_config["shard_permissions"][0]["shards"]
        original = role1_config["shard_permissions"][0]["shards"]
        role1_config["shard_permissions"][0]["shards"] = role0_shards
        role1_config_path.write_text(json.dumps(role1_config, sort_keys=True, indent=2) + "\n")
        record["unauthorized_shard"] = {
            "config": str(role1_config_path),
            "original_shards": original,
            "rewritten_shards": role0_shards,
            "rewritten_sha256": digest_bytes(role1_config_path.read_bytes()),
        }

    # 2. Credentials and configuration files.
    identities = [controller, authority, user, *providers]
    certificates = provision_identities(bootstrap, namespace, identities, ndnsec)
    cert_files: dict[str, dict[str, Path]] = {}
    for identity, pair in certificates.items():
        stem = identity.strip("/").replace("/", "-")
        cert_files[identity] = {}
        for kind, certificate in pair.items():
            path = work / "certs" / f"{stem}-{kind}.cert"
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(certificate)
            cert_files[identity][kind] = path
    owner = {"router": {controller, authority}, "requester": {user}}
    default_identity = {"router": controller, "requester": user}
    for node, identity in zip(provider_nodes, providers):
        owner[node] = {identity}
        default_identity[node] = identity
    record["homes"] = [clone_home(bootstrap, homes[node], owner[node], ndnsec,
                                  default_identity[node]) for node in sorted(homes)]
    for node, home in homes.items():
        write_text(home / ".ndn" / "client.conf", f"transport=unix:///run/nfd/{node}.sock\n")

    authority_private, authority_public = ed25519_keypair(authority_dir, "authority")
    requester_private, requester_public = ed25519_keypair(requester_dir, "requester")
    # Every Provider owns its own recipient (NAC decryption) and offer-signing key.
    recipient_keys: dict[str, tuple[Path, Path]] = {}
    offer_keys: dict[str, tuple[Path, Path]] = {}
    for identity, directory in zip(providers, provider_dirs):
        recipient_keys[identity] = ed25519_keypair(directory, "recipient")
        offer_keys[identity] = ed25519_keypair(directory, "offer")
    content_key = authority_dir / "content.key"
    content_key.write_bytes(os.urandom(32))
    content_key.chmod(0o600)
    content_key_id = "installed-training-probe-content-key"

    trust_schema = work / "trust-schema.conf"
    anchors = [cert_files[identity][kind] for identity in sorted(cert_files)
               for kind in ("rsa", "ecdsa")]
    write_text(trust_schema, render_anchored_probe_validation_schema(
        namespace, anchors, sync_prefix=group))
    policy = work / "controller-policy.conf"
    write_text(policy, policy_text(controller, authority, user, providers, service,
                                   tuple(grant_services)))

    offer_entries = []
    offer_key_files: dict[str, str] = {}
    for identity in providers:
        signing_key = identity + "/KEY/" + ECDSA_SIGNING_KEY_ID
        certificate, key_prefix = certificate_names(bootstrap, signing_key, ndnsec)
        if key_prefix != signing_key:
            raise SystemExit(f"provider signing key prefix mismatch: {key_prefix}")
        offer_key_id = public_key_id(offer_keys[identity][1])
        offer_key_files[offer_key_id] = str(offer_keys[identity][1])
        offer_entries.append({
            "provider": identity,
            "service": service,
            "keyLocatorPrefix": key_prefix,
            "signerKeyId": offer_key_id,
            "certificateName": certificate,
        })
    candidate_id = hashlib.sha256(f"installed-training-probe:{work}".encode()).hexdigest()
    candidate_digest = "sha256:" + candidate_id
    offer_policy = {
        "schema": "spec180-provider-offer-trust-v1",
        "candidateId": candidate_id,
        "candidateDigest": candidate_digest,
        "trustSchema": group + "/trust",
        "entries": offer_entries,
    }

    authority_config = {
        "schema": "ndnsf-di-native-authority-v1",
        "run_for_ms": args.run_for_ms,
        "permission_bootstrap_ms": 60000,
        "max_grant_ttl_ms": 600000,
        "authority": {
            "identity": authority,
            "service": AUTHORITY_SERVICE,
            "group": group,
            "controller_identity": controller,
            "requester_identity": user,
            "protection_epoch": PROTECTION_EPOCH,
            "content_key_id": content_key_id,
            "trust_schema_file": str(trust_schema),
            "authority_private_key_file": str(authority_private),
            "requester_public_key_file": str(requester_public),
            "content_key_file": str(content_key),
            "allowed_model_manifests": manifest_digests,
            # The Authority authorizes the published source of every manifest it
            # admits; the requester publishes one canonical model manifest per
            # probe catalog and the issuer matches it field by field.
            "publication_sources": {
                catalog["source"]["model_manifest_digest"]: {
                    "model_name": catalog["model"]["model_name"],
                    "model_content_digest": catalog["model"]["content_digest"],
                    "canonical_source_digest": catalog["source"]["digest"],
                    "artifact_profile_digest": catalog["recipe"]["artifact_profile_digest"],
                }
                for catalog in (train_catalog, predict_catalog)
            },
            "recipient_public_key_files": {identity: str(recipient_keys[identity][1])
                                           for identity in providers},
        },
    }
    authority_config_path = authority_dir / "authority.json"
    write_json(authority_config_path, authority_config, 0o600)

    requester_config = {
        "schema": "ndnsf-di-native-requester-v1",
        "core": {
            "requester_identity": user,
            "authority_identity": controller,
            "group": group,
            "trust_schema_file": str(trust_schema),
        },
        "grant": {
            "authority_identity": authority,
            "authority_service": AUTHORITY_SERVICE,
            "protection_epoch": PROTECTION_EPOCH,
            "requester_private_key_file": str(requester_private),
            "authority_public_key_file": str(authority_public),
        },
        "offer_admission": {
            "policy": offer_policy,
            "public_key_files": offer_key_files,
            "candidate_digest": candidate_digest,
        },
        "limits": {
            "bootstrap_ms": 120000,
            "max_source_bytes": max_source_bytes,
            "max_assembled_bytes": max_assembled_bytes,
            "large_data_ims_limit": 8192,
        },
        "request": {
            "service": service,
            "task": "task",
            "adapter_composition_digest": digest_bytes(
                canonical_bytes(train_catalog["model"]["adapter"])),
            "task_descriptor_digest": digest_bytes(b"installed-training-probe-task"),
            "input_layout_digest": digest_bytes(canonical_bytes(manifest["geometry"])),
            "security_policy_digest": digest_bytes(canonical_bytes(
                {"protection_epoch": PROTECTION_EPOCH,
                 "policy": "installed-training-probe-protected-placement-v1"})),
            "generation_mode": "TOKEN_DIAGNOSTIC",
            "timeout_ms": 600000,
            "ack_timeout_ms": 30000,
            "max_candidates": 1,
            "max_policy_ms": 30000,
            "max_reentries": 1,
            "no_progress_ms": 120000,
            "max_segments": 4096,
            "provider_names": list(providers),
        },
    }
    requester_config_path = requester_dir / "requester.json"
    write_json(requester_config_path, requester_config, 0o600)

    # The installed Provider resolves its protected-grant credentials from a
    # trust-root registry that sits beside the authority public-key hint, and it
    # reads the referenced key relative to the registry's grandparent directory.
    # Every Provider gets its own registry, recipient key map, local
    # configuration and statistics file.
    registry_key = work / "authority-public.pem"
    shutil.copyfile(authority_public, registry_key)
    controller_certificate = work / "certs" / "controller-certificate.cert"
    shutil.copyfile(cert_files[controller]["rsa"], controller_certificate)
    provider_configurations: list[dict] = []
    for role, (identity, directory, node) in enumerate(zip(providers, provider_dirs,
                                                           provider_nodes)):
        provider_authority_hint = directory / "authority-public.pem"
        shutil.copyfile(authority_public, provider_authority_hint)
        write_json(directory / "trust-root-registry-v1.json", {
            "schemaVersion": 1,
            "status": "CONFIGURED",
            "artifactPolicyAuthority": {
                "acceptedModelFamilies": [train_catalog["model"]["model_name"],
                                          predict_catalog["model"]["model_name"]],
                "authorityId": authority,
                "grantSchema": "ndnsf-di-key-grant-v1",
                "keyId": "installed-training-probe-artifact-policy-ed25519",
                "protectionEpochs": [PROTECTION_EPOCH],
                "publicKeyAlgorithm": "ed25519",
                "publicKeyPath": registry_key.name,
                "publicKeySha256": digest_bytes(registry_key.read_bytes()),
                "signatureAlgorithm": "ed25519",
            },
        }, 0o600)
        recipient_map = directory / "recipient-key-map.json"
        write_json(recipient_map, {identity: str(recipient_keys[identity][0])}, 0o600)
        statistics_path = evidence / ("provider-statistics.jsonl" if args.providers == 1
                                      else f"provider-statistics-{node}.jsonl")
        role_arguments = list(per_role_arguments[role])
        if args.scenario == "inference-only-provider" and role == 1:
            # Keep the inference-only Provider: drop its local training grant
            # and training artifact cache so it advertises no training capability.
            stripped: list[str] = []
            skip_next = False
            for index, token in enumerate(role_arguments):
                if skip_next:
                    skip_next = False
                    continue
                if token in ("--training-config", "--artifact-cache-dir"):
                    skip_next = True
                    continue
                stripped.append(token)
            role_arguments = stripped
        local_provider_arguments = [
            "--provider", identity, "--service", service, "--group", group,
            "--controller", controller, "--trust-schema", str(trust_schema),
            "--selection-offer-key-file", str(offer_keys[identity][0]),
            "--statistics-file", str(statistics_path),
            "--onnx-cpu-threads", str(len(cpu_sets[role])),
            "--run-for-ms", str(args.run_for_ms),
        ] + role_arguments
        if args.dataset == "qwen" and manifest.get("recipe_schema") == "qwen-two-block-lora-v1":
            # DP-1 spent 75 s admitting the sequence shard before the first update.
            # Budget for that check and all 32 steps on the same execution lease.
            local_provider_arguments.extend(["--admission-lease-ttl-ms", "180000"])
        local_provider_config = {
            "schema": "ndnsf-di-local-provider-v1",
            "credential_home": str(homes[node]),
            "client_transport": f"unix:///run/nfd/{node}.sock",
            "controller_certificate_file": str(controller_certificate),
            "grant_authority_public_key_file": str(provider_authority_hint),
            "recipient_key_map_file": str(recipient_map),
            "arguments": local_provider_arguments,
        }
        local_provider_path = directory / "local-provider.json"
        write_json(local_provider_path, local_provider_config, 0o600)
        provider_configurations.append({
            "role": role, "identity": identity, "node": node,
            "config": str(local_provider_path), "arguments": local_provider_arguments,
            "statistics": str(statistics_path),
            "training_config": next((value for index, value in
                                     enumerate(local_provider_arguments)
                                     if index > 0 and
                                     local_provider_arguments[index - 1] == "--training-config"),
                                    None),
        })
    record["provider_arguments"] = (provider_configurations[0]["arguments"]
                                    if args.providers == 1
                                    else {str(item["role"]): item["arguments"]
                                          for item in provider_configurations})
    record["controller_grant_services"] = grant_services
    record["configuration"] = {
        "binaryOptimizerDigest": args.binary_optimizer_digest,
        "authority": str(authority_config_path), "requester": str(requester_config_path),
        "local_provider": (provider_configurations[0]["config"] if args.providers == 1
                           else [item["config"] for item in provider_configurations]),
        "policy": str(policy),
        "trust_schema": str(trust_schema), "model_manifest_digests": manifest_digests,
        "offer_key_ids": sorted(offer_key_files), "candidate_digest": candidate_digest,
        "max_source_bytes": max_source_bytes, "max_assembled_bytes": max_assembled_bytes,
    }

    # 3. MiniNDN topology with the maintained route management.
    from minindn.apps.app_manager import AppManager
    from minindn.apps.nfd import Nfd
    from minindn.helpers.ndn_routing_helper import NdnRoutingHelper
    from minindn.helpers.nfdc import Nfdc
    from minindn.minindn import Minindn
    from minindn.util import getPopen

    sys.argv = [sys.argv[0]]
    Minindn.cleanUp()
    ndn = Minindn(topoFile=str(topology), controller=None, workDir=str(work / "minindn"))
    processes: list[tuple] = []
    ndn_started = False
    record["topology_nodes"] = sorted(host.name for host in ndn.net.hosts)

    def node_env(node: str, home: Path, log: str = "*=NONE") -> dict:
        env = pib_env(home, node)
        env["NDN_LOG"] = log
        env.update(actor_env)
        env["NDN_CLIENT_CONF"] = str(home / ".ndn" / "client.conf")
        env["NDNSF_CONTROLLER_CERT_FILE"] = str(controller_certificate)
        env["NDNSF_ARTIFACT_CACHE_DIR"] = str(work / "artifact-cache" / node)
        env["NDNSF_REQUEST_LARGE_DATA_DIR"] = str(work / "large-data" / node)
        return env

    def isolated_command(command: str, node: str, visible_role: int | None = None) -> list[str]:
        # MiniNDN shares the host filesystem. Mask all preparation inputs, including
        # the UCI archive or intermediate Qwen activations, as well as foreign shards.
        setup = []

        def mask(directory: Path) -> None:
            setup.append("mount -t tmpfs -o ro,nosuid,nodev,noexec,size=4k tmpfs " +
                         shlex.quote(str(directory)))

        for role, path in enumerate(local_shards):
            if role == visible_role:
                setup.append("test -r " + shlex.quote(str(path)))
            else:
                mask(path.parent.parent)
                setup.append("test ! -e " + shlex.quote(str(path)))
        if raw_inputs is not None:
            mask(raw_inputs)
            for name in dataset_files:
                setup.append("test ! -e " + shlex.quote(str(raw_inputs / name)))
            if args.dataset == "digits":
                setup.append("test ! -e " + shlex.quote(str(raw_inputs / "download")))
        if args.dataset == "qwen" or (node == "requester" and not args.no_hide_source_tree):
            mask(ROOT)
        if args.dataset == "qwen":
            setup.append("test ! -e " + shlex.quote(str(ROOT / "Experiments/recipes/qwen-lora-routing.json")))
            if node != "requester":
                for key in ("heldout", "reference"):
                    path = shlex.quote(manifest[key])
                    setup += [f"mount --bind /dev/null {path}", f"test -c {path}"]
        visible = "none" if visible_role is None else str(visible_role)
        setup.append(f"echo NDNSF_TRAINING_SHARD_VISIBILITY node={node} visible_role={visible} "
                     f"hidden_roles={len(local_shards) - int(visible_role is not None)} "
                     f"raw_tables_hidden={int(raw_inputs is not None)} >&2")
        setup.append(command)
        return ["unshare", "--mount", "--propagation", "private", "bash", "-c",
                " && ".join(setup)]

    def start(node: str, label: str, command: str, env: dict,
              visible_role: int | None = None):
        log = evidence / f"{label}.log"
        handle = log.open("wb")
        process = getPopen(ndn.net[node], isolated_command(command, node, visible_role), envDict=env,
                           stdout=handle, stderr=subprocess.STDOUT)
        processes.append((process, handle, log, label))
        return process, log

    def inspect_node(node: str, *command: str) -> str:
        result = getPopen(ndn.net[node], list(command),
                          envDict={"NDN_CLIENT_TRANSPORT": f"unix:///run/nfd/{node}.sock",
                                   "PATH": "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"},
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            stdout, stderr = result.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            result.kill()
            result.communicate()
            raise
        if result.returncode != 0:
            raise RuntimeError(f"{' '.join(command)} failed on {node}: "
                               f"{stderr.decode(errors='replace')}")
        return stdout.decode(errors="replace")

    def forwarding_snapshot(phase: str) -> dict:
        snapshot = {}
        for node in record["topology_nodes"]:
            app = nfds[node]
            pid = app.process.pid
            namespace_id = os.readlink(f"/proc/{pid}/ns/net")
            if (app.process.poll() is not None or Path(f"/proc/{pid}/exe").resolve().name != "nfd"
                    or namespace_id != os.readlink(f"/proc/{ndn.net[node].pid}/ns/net")):
                raise RuntimeError(f"wrong NFD process or namespace on {node}")
            interfaces = {item["ifname"]: item for item in
                          json.loads(inspect_node(node, "ip", "-j", "-s", "addr", "show"))
                          if item["ifname"] != "lo"}
            links = []
            for interface in ndn.net[node].intfList():
                if not interface.link:
                    continue
                pair = interface.link
                other = pair.intf2 if interface is pair.intf1 else pair.intf1
                peer = other.node.name
                info = interfaces.pop(interface.name)
                address, = [a["local"] for a in info["addr_info"] if a["family"] == "inet"]
                counters = info["stats64"]
                links.append({
                    "peer": peer, "ip": address, "peer_ip": other.IP(),
                    "interface": interface.name, "mtu": info["mtu"],
                    "rxBytes": counters["rx"]["bytes"], "txBytes": counters["tx"]["bytes"],
                    "qdisc": inspect_node(node, "tc", "qdisc", "show", "dev", interface.name),
                    "class": inspect_node(node, "tc", "class", "show", "dev", interface.name),
                    **declared_links[frozenset((node, peer))],
                })
            if interfaces:
                raise RuntimeError(f"unexpected interfaces on {node}: {sorted(interfaces)}")
            snapshot[node] = {
                "host": node, "socket": app.sockFile, "pid": pid, "netns": namespace_id,
                "status": inspect_node(node, "nfdc", "status", "show"), "links": links,
                **{kind: inspect_node(node, "nfdc", kind, "list")
                   for kind in ("face", "route", "fib", "strategy")},
            }
        write_json(evidence / f"forwarding-{phase}.json", snapshot)
        return snapshot

    def read_cs(phase: str) -> None:
        readings = trace[phase] = {}
        for node in record["topology_nodes"]:
            readings[node] = inspect_node(node, "nfdc", "cs", "info")
            info = dict(re.findall(r"(\w+)\s*=\s*(\w+)", readings[node]))
            expected = args.gradient_trace if node == "router" else "on"
            if (info.get("capacity") != "1000" or info.get("admit") != expected or
                    info.get("serve") != expected):
                raise RuntimeError(f"unexpected CS configuration on {node} during {phase}")

    provider_sampler_stop = threading.Event()
    provider_sampler_threads: list[threading.Thread] = []
    try:
        ndn.start()
        ndn_started = True
        hosts = [host for host in ndn.net.hosts if not args.gradient_trace or host.name != "router"]
        manager = AppManager(ndn, hosts, Nfd, csSize=1000, logLevel="INFO")
        nfds = {app.node.name: app for app in manager}
        if args.gradient_trace:
            from minindn.apps.application import Application

            trace = record["gradientTrace"] = {
                "routerCs": args.gradient_trace, "log": "nfd.router.log",
                "maxBytes": 512 << 20, "complete": False,
            }
            # Keep MiniNDN's generated node configuration and namespace. Give the
            # router to the actor drain below so SIGTERM flushes its final records.
            router = nfds["router"] = Nfd(ndn.net["router"], csSize=1000, logLevel="INFO")
            run(["infoedit", "-f", router.confFile, "-s", "log.Forwarder", "-v", "DEBUG"])
            router.logDir = str(evidence)
            Application.start(router, ["prlimit", f"--fsize={trace['maxBytes']}", "--",
                                       "nfd", "--config", router.confFile], logfile=trace["log"])
            processes.append((router.process, router.logfile, evidence / trace["log"], "nfd.router"))
            Minindn.sleep(0.5)
            trace["csConfig"] = inspect_node("router", "nfdc", "cs", "config", "capacity", "1000",
                                             "admit", args.gradient_trace, "serve", args.gradient_trace)
            read_cs("csBefore")
        # The installed NdnRoutingHelper parses a link's routing cost with int(),
        # which rejects the maintained 0.05ms link delay. Normalize only that
        # cost input; the created links keep the topology's netem delay.
        routing_costs = {}
        declared_links = {}
        for source, destination, params in ndn.net.topo.links(withInfo=True):
            declared = str(params.get("delay", "1ms"))
            declared_links[frozenset((source, destination))] = dict(delay=declared, bw=params["bw"])
            try:
                int(declared.replace("ms", ""))
                routing_costs[f"{source}-{destination}"] = declared
            except ValueError:
                params["delay"] = "1ms"
                routing_costs[f"{source}-{destination}"] = f"{declared} -> 1ms (cost only)"
        record["routing_costs"] = routing_costs
        routing = NdnRoutingHelper(ndn.net, Nfdc.PROTOCOL_UDP, "link-state")
        routing.addOrigin([ndn.net["router"]], [controller, controller + "/KEY",
                                                authority, authority + "/KEY"])
        routing.addOrigin([ndn.net["requester"]], [user, user + "/KEY"])
        for node, identity in zip(provider_nodes, providers):
            routing.addOrigin([ndn.net[node]], [identity, identity + "/KEY"])
        routing.addOrigin([ndn.net["requester"], *[ndn.net[node] for node in provider_nodes]],
                          [group])
        routing.calculateRoutes()
        time.sleep(2.0)
        configure_prefix_roles(ndn, actors=[controller, authority, user, *providers],
                               groups=[group], data_roots=[namespace],
                               receipt=evidence / "prefix-role-strategies.json")
        record["phases"]["topology"] = {"started": True, "nodes": record["topology_nodes"]}
        star = runpy.run_path(str(ROOT / "Experiments/check-minindn-star.py"))
        star_config = star["training_config"](record)
        before = forwarding_snapshot("before")
        star["check_snapshot"](star_config, before)

        # 4. Installed Controller and ArtifactAuthority on the router node.
        controller_env = node_env("router", homes["router"])
        keyring = homes["router"] / "controller.keyring"
        if not keyring.exists():
            with os.fdopen(os.open(keyring, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w") as stream:
                stream.write("controller-abe " + os.urandom(32).hex() + "\n")
        controller_env["NDNSF_FILE_KEYRING"] = str(keyring)
        controller_env["NDNSF_CONTROLLER_GENERATION_STATE"] = str(work / "controller-generation.state")
        controller_command = (
            f"exec {shlex.quote(str(controller_binary))} "
            f"--controller-prefix {shlex.quote(controller)} --policy-file {shlex.quote(str(policy))} "
            f"--trust-schema {shlex.quote(str(trust_schema))} "
            f"--ensure-identities {shlex.quote(','.join([authority, *providers, user]))} "
            f"--no-serve-certificates --run-for-ms {args.run_for_ms}")
        controller_process, controller_log = start("router", "controller", controller_command,
                                                   controller_env)
        wait_for_marker(controller_process, controller_log, ("ServiceController started",),
                        args.startup_timeout)
        time.sleep(0.5)
        authority_command = (f"exec {shlex.quote(str(authority_binary))} "
                             f"--config {shlex.quote(str(authority_config_path))}")
        authority_process, authority_log = start("router", "authority", authority_command,
                                                 controller_env)
        wait_for_marker(authority_process, authority_log, ("NATIVE_GRANT_AUTHORITY_READY",),
                        args.startup_timeout)
        record["phases"]["control"] = {"controller": str(controller_log),
                                       "authority": str(authority_log)}

        # 5. Installed Providers with the arguments the probe printed, one per
        # logical training role, each on its own leaf.
        record["phases"]["providers"] = []
        for item in provider_configurations:
            node = item["node"]
            label = "provider" if args.providers == 1 else f"provider-{item['role']}"
            if args.scenario == "missing-member" and item["role"] == 1:
                # The missing-member scenario deliberately leaves the second
                # Provider down; its identity, route and grant still exist.
                record["phases"]["providers"].append({
                    "role": item["role"], "identity": item["identity"], "node": node,
                    "skipped": "missing-member", "training_config": item["training_config"]})
                continue
            cpus = cpu_sets[item["role"]]
            provider_command = (f"exec {shlex.quote(taskset)} -c {','.join(map(str, cpus))} "
                                f"{shlex.quote(str(provider_binary))} "
                                f"--config {shlex.quote(item['config'])}")
            provider_process, provider_log = start(
                node, label, provider_command, node_env(node, homes[node], log=args.actor_log),
                visible_role=item["role"] if item["training_config"] else None)
            ready = wait_for_provider_ready(provider_process, provider_log,
                                            Path(item["statistics"]), args.startup_timeout)
            provider_pid = provider_process.pid
            # mnexec, the shell and taskset all exec the next program in this PID.
            if not Path(f"/proc/{provider_pid}/exe").samefile(provider_binary):
                raise RuntimeError(f"{node} PID {provider_pid} is not the installed Provider")
            actual_cpus = sorted(os.sched_getaffinity(provider_pid))
            if actual_cpus != cpus:
                raise RuntimeError(f"{node} CPU affinity {actual_cpus} differs from {cpus}")
            record["phases"]["providers"].append({
                "role": item["role"], "identity": item["identity"], "node": node,
                "pid": provider_pid, "cpus": actual_cpus,
                "log": str(provider_log), "ready": ready,
                "statistics": item["statistics"]})
        record["phases"]["provider"] = record["phases"]["providers"][0]
        record["phases"]["readySeconds"] = round(time.monotonic() - deployment_started, 3)

        # 6. Probe verify on the requester node, outside the source checkout.
        # `--verify-repeat N` runs the verifier N times on the same deployment
        # and work root: round 1 is the cold round (the Providers have no
        # session or material cache yet) and later rounds are warm rounds that
        # reuse read-only material with fresh requests and fresh initial state.
        verify_base = [str(probe), "verify", "--work-root", str(probe_root),
                       "--requester-config", str(requester_config_path)]
        if args.mode == "fedavg":
            verify_base += ["--mode", "fedavg", "--rounds", str(args.rounds)]
        else:
            verify_base += ["--steps", str(args.steps)]
        if args.providers > 1:
            verify_base += ["--replicas", str(args.providers)]
        if args.hierarchical:
            verify_base += ["--hierarchical"]
        if args.binary_optimizer_digest:
            verify_base += ["--binary-optimizer-digest"]
        if args.placement == "fixed":
            verify_base += ["--placement", "fixed"]
        if args.adamw_resume:
            verify_base += ["--adamw-resume"]
        if args.check_cli:
            verify_base += ["--check-cli"]
        if raw_inputs is not None:
            verify_base += ["--dataset", args.dataset]
        if args.scenario != "normal":
            verify_base += ["--scenario", args.scenario,
                            "--cancel-after-ms", str(args.cancel_after_ms)]
        if args.verify_repeat > 1:
            verify_base += ["--print-result-digest"]
        if args.check_progress:
            verify_base += ["--check-progress"]
        verify_env = node_env("requester", homes["requester"], log=args.actor_log)

        def wrap_hidden(command: list[str]) -> list[str]:
            inner = ("cd " + shlex.quote(str(work)) + " && exec " +
                     " ".join(shlex.quote(item) for item in command))
            return isolated_command(inner, "requester")

        def process_table() -> dict[int, dict]:
            """Snapshot /proc: ppid, VmHWM, VmRSS and CPU ticks per process."""
            table: dict[int, dict] = {}
            for entry in Path("/proc").iterdir():
                if not entry.name.isdigit():
                    continue
                pid = int(entry.name)
                try:
                    stat = (entry / "stat").read_text()
                    status = (entry / "status").read_text()
                except OSError:
                    continue
                record_pid = {"ppid": 0, "cpuTicks": 0}
                try:
                    fields = stat.rsplit(")", 1)[1].split()
                    record_pid["ppid"] = int(fields[1])
                    record_pid["cpuTicks"] = int(fields[11]) + int(fields[12])
                except (IndexError, ValueError):
                    continue
                for line in status.splitlines():
                    if line.startswith("VmHWM:"):
                        record_pid["vmHwmBytes"] = int(line.split()[1]) * 1024
                    elif line.startswith("VmRSS:"):
                        record_pid["vmRssBytes"] = int(line.split()[1]) * 1024
                table[pid] = record_pid
            return table

        def sample_tree(root_pid: int) -> dict:
            """Aggregate RSS/CPU over a process and all its descendants, so a
            wrapper (unshare/bash) is not mistaken for the measured program."""
            table = process_table()
            members = {root_pid}
            changed = True
            while changed:
                changed = False
                for pid, item in table.items():
                    if pid not in members and item["ppid"] in members:
                        members.add(pid)
                        changed = True
            sample = {"vmHwmBytes": 0, "vmRssBytes": 0, "cpuTicks": 0, "pids": len(members)}
            for pid in members:
                item = table.get(pid)
                if not item:
                    continue
                sample["vmHwmBytes"] = max(sample["vmHwmBytes"], item.get("vmHwmBytes", 0))
                sample["vmRssBytes"] += item.get("vmRssBytes", 0)
                sample["cpuTicks"] += item.get("cpuTicks", 0)
            return sample

        def start_sampler(pid: int, stop: threading.Event, samples: list[dict]) -> None:
            while not stop.is_set():
                sample = sample_tree(pid)
                if sample["pids"]:
                    samples.append(sample)
                stop.wait(0.1)

        def summarize_samples(samples: list[dict]) -> dict:
            if not samples:
                return {}
            return {
                "vmHwmBytes": max((item.get("vmHwmBytes", 0) for item in samples), default=0),
                "vmRssMaxBytes": max((item.get("vmRssBytes", 0) for item in samples), default=0),
                "cpuTicks": max((item.get("cpuTicks", 0) for item in samples), default=0)
                            - min((item.get("cpuTicks", 0) for item in samples), default=0),
                "samples": len(samples),
            }

        # Provider resource sampling covers the whole verify phase; the PID is
        # the installed Provider process (the launcher shell execs into it).
        provider_samples: dict[str, list[dict]] = {}
        for item in record["phases"]["providers"]:
            if item.get("skipped"):
                continue
            pid = item.get("pid")
            if pid is None:
                continue
            samples: list[dict] = []
            provider_samples[item["identity"]] = samples
            thread = threading.Thread(target=start_sampler,
                                      args=(pid, provider_sampler_stop, samples),
                                      daemon=True)
            thread.start()
            provider_sampler_threads.append(thread)

        statistics_paths = [Path(item["statistics"]) for item in provider_configurations
                            if item.get("statistics")]

        actor_pids = {"controller": controller_process.pid, "authority": authority_process.pid}
        actor_pids.update({"nfd/" + node: state["pid"] for node, state in before.items()})
        actor_pids.update({item["node"]: item["pid"] for item in record["phases"]["providers"]
                           if not item.get("skipped")})
        record["clock_ticks_per_second"] = os.sysconf("SC_CLK_TCK")

        routers = ("router", "router2") if args.sites else ("router",)
        site_interfaces = {}
        if args.sites:
            for node in routers:
                interface, = (link["interface"] for link in before[node]["links"]
                              if link["peer"] in routers)
                site_interfaces[node] = interface

        def router_octets() -> dict[str, int]:
            """Collect per-interface counters at the routers bounding the request window."""
            totals = {}
            for node in routers:
                rows = json.loads(inspect_node(node, "ip", "-j", "-s", "link", "show"))
                for row in rows:
                    interface = row["ifname"]
                    if interface == "lo":
                        continue
                    if interface + "/tx" in totals:
                        raise RuntimeError(f"ambiguous router interface: {interface}")
                    for direction in ("rx", "tx"):
                        totals[interface + "/" + direction] = row["stats64"][direction]["bytes"]
            return totals

        def run_requester(command: list[str], label: str) -> tuple[dict, str]:
            """Run and drain one isolated Requester before reusing its NDN identity."""
            requester_samples: list[dict] = []
            sampler_stop = threading.Event()
            initial_usage = process_table()
            initial_bytes = router_octets()
            started_at = time.monotonic()
            process = getPopen(ndn.net["requester"], wrap_hidden(command), envDict=verify_env,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            sampler = threading.Thread(target=start_sampler,
                                       args=(process.pid, sampler_stop, requester_samples),
                                       daemon=True)
            sampler.start()
            timed_out = False
            try:
                output, _ = process.communicate(timeout=args.verify_timeout)
            except subprocess.TimeoutExpired:
                process.kill()
                output, _ = process.communicate()
                timed_out = True
            finally:
                sampler_stop.set()
                if process.poll() is None:
                    process.kill()
                    process.communicate()
                sampler.join(timeout=2)
            elapsed = time.monotonic() - started_at
            final_bytes = router_octets()
            final_usage = process_table()
            usage = {}
            for actor, pid in actor_pids.items():
                if pid not in initial_usage or pid not in final_usage:
                    raise RuntimeError(f"{actor} disappeared during {label}")
                usage[actor] = {
                    "pid": pid,
                    "cpuTicks": final_usage[pid]["cpuTicks"] - initial_usage[pid]["cpuTicks"],
                    "vmHwmBytes": final_usage[pid].get("vmHwmBytes"),
                }
            if (initial_bytes.keys() != final_bytes.keys() or
                    any(final_bytes[key] < value for key, value in initial_bytes.items())):
                raise RuntimeError("router interface counters changed or reset during " + label)
            log_text = output.decode(errors="replace")
            (evidence / f"probe-{label}.log").write_text(log_text, encoding="utf-8")
            checks = [line for line in log_text.splitlines()
                      if line.startswith(("CHECK ", "REPORT", "NOTE ", "FAILURE ",
                                          "SCENARIO ", "NDNSF_DI_TRAINING_RESULT "))]
            receipt = {
                "seconds": round(elapsed, 3),
                "routerBytes": {key: final_bytes[key] - value
                                for key, value in initial_bytes.items()},
                "pid": process.pid, "command": command,
                "actors": usage,
                "exit": process.returncode, "timeout": timed_out, "checks": checks,
                "requester": summarize_samples(requester_samples),
                "source_tree_hidden": not args.no_hide_source_tree,
            }
            if args.sites:
                # Each direction is measured once at source TX. Peer RX is a
                # separate observation, sampled in a different namespace.
                receipt["siteBytes"] = {
                    source + "/" + peer: {
                        "txBytes": receipt["routerBytes"][site_interfaces[source] + "/tx"],
                        "rxBytes": receipt["routerBytes"][site_interfaces[peer] + "/rx"],
                    }
                    for source, peer in (("router", "router2"), ("router2", "router"))
                }
            for tag in ("result-digest", "parameter-digest", "restore-digest",
                        "optimizer-digest", "prediction-digest", "restored-version",
                        "training-request-id", "training-us"):
                marker = f"NOTE {tag}="
                for line in checks:
                    if line.startswith(marker):
                        value = line[len(marker):].strip()
                        receipt[tag.replace("-", "_")] = (
                            int(value) if tag in ("training-us", "restored-version") else value)
            return receipt, log_text

        round_results: list[dict] = []
        record["phases"]["rounds"] = round_results
        evaluate_ok = True
        verify_ok = True
        for round_index in range(1, args.verify_repeat + 1):
            suffix = "" if args.verify_repeat == 1 else f"-{round_index}"
            round_record, verify_text = run_requester(verify_base, f"verify{suffix}")
            round_record.update({"round": round_index, "cold": round_index == 1})
            round_results.append(round_record)
            # A cancelled training request logs its remote cancellation receipt
            # from the client; record and require it for the cancel scenario.
            cancellation_receipts = [
                line for line in verify_text.splitlines()
                if "NDNSF_DI_NATIVE_CANCELLATION_RECEIPT" in line]
            # Each failure scenario has its own first boundary in the verifier
            # log; record and require the distinguishing line so the injected
            # condition is not confused with an unrelated placement failure.
            if args.scenario == "missing-member":
                boundary_ok = any("no distinct training Provider assignment" in line
                                  for line in verify_text.splitlines())
                round_record["scenarioBoundary"] = {
                    "required": "no distinct training Provider assignment",
                    "matched": boundary_ok}
                verify_ok = verify_ok and boundary_ok
            elif args.scenario == "unauthorized-shard":
                boundary_ok = any(
                    "does not authorize every training shard of role trainer-1" in line
                    for line in verify_text.splitlines())
                round_record["scenarioBoundary"] = {
                    "required": "does not authorize every training shard of role trainer-1",
                    "matched": boundary_ok}
                verify_ok = verify_ok and boundary_ok
            elif args.scenario == "inference-only-provider":
                boundary_ok = any(
                    "fixed placement Provider was not admitted" in line
                    for line in verify_text.splitlines())
                round_record["scenarioBoundary"] = {
                    "required": "fixed placement Provider was not admitted",
                    "matched": boundary_ok}
                verify_ok = verify_ok and boundary_ok
            if args.scenario == "cancel":
                round_record["cancellationReceipts"] = cancellation_receipts
                expected_roles = args.providers
                receipt_ok = any(
                    f"expected={expected_roles}" in line and
                    f"fenced={expected_roles}" in line and
                    f"drained={expected_roles}" in line
                    for line in cancellation_receipts)
                if not receipt_ok:
                    verify_ok = False
                round_record["cancellationReceiptOk"] = receipt_ok
            verify_ok = verify_ok and round_record["exit"] == 0
            if round_index == 1:
                record["phases"]["verify"] = dict(round_record)
            if args.adamw_resume and round_record["exit"] == 0:
                expected = round_record.get("restore_digest")
                if not expected:
                    raise RuntimeError("continuous training returned no restore receipt")
                resume, _ = run_requester(verify_base + ["--restore", expected],
                                          f"resume{suffix}")
                round_record["resume"] = resume
                verify_ok = (verify_ok and resume["exit"] == 0 and
                             resume["pid"] != round_record["pid"] and
                             resume.get("restored_version") == 2 and
                             bool(resume.get("training_request_id")) and
                             resume["training_request_id"] != round_record["training_request_id"])
            if args.check_cli and round_record["exit"] == 0:
                output_path = probe_root / "cli-output.bin"
                command = [str(requester_binary), "--config", str(probe_root / "cli-requester.json"),
                           "--train", str(probe_root / "cli-program.json"),
                           "--spec", str(probe_root / "cli-spec.json"),
                           "--prediction-config", str(probe_root / "cli-predict.json"),
                           "--output", str(output_path)]
                cli, _ = run_requester(command, "cli")
                round_record["cli"] = cli
                reports = [json.loads(line.split(" ", 1)[1]) for line in cli["checks"]
                           if line.startswith("NDNSF_DI_TRAINING_RESULT ")]
                cli["matchesSdk"] = (
                    cli["exit"] == 0 and len(reports) == 1 and output_path.is_file() and
                    reports[0]["resultDigest"] == digest_bytes(output_path.read_bytes()) and
                    reports[0]["requestId"] != round_record["training_request_id"] and
                    reports[0]["finalVersion"] == args.steps and reports[0]["memberCount"] == 1 and
                    reports[0]["parameterDigest"] == round_record["parameter_digest"])
                verify_ok = verify_ok and cli["matchesSdk"]
            # Snapshot the cumulative Provider statistics per round so the
            # accounting summarizer can split cold and warm rounds.
            round_directory = evidence / f"round-{round_index}"
            round_directory.mkdir(exist_ok=True)
            for statistics in statistics_paths:
                if statistics.exists():
                    target = round_directory / statistics.name
                    target.write_bytes(statistics.read_bytes())
                    round_record.setdefault("providerStatistics", {})[statistics.name] = {
                        "bytes": target.stat().st_size,
                        "sha256": digest_bytes(target.read_bytes())}

            # 7. Reload the adapter in a separate process after the training
            # verifier has released its Runtime and NDN Face.
            if raw_inputs is not None and round_record["exit"] == 0:
                evaluate_command = [str(probe), "evaluate", "--work-root", str(probe_root),
                                    "--requester-config", str(requester_config_path)]
                if args.dataset == "qwen":
                    evaluate_command += ["--dataset", "qwen"]
                evaluate_record, _ = run_requester(evaluate_command, f"evaluate{suffix}")
                evaluate_record["report"] = next(
                    (line for line in reversed(evaluate_record["checks"])
                     if line.startswith("REPORT ")), "REPORT total=0 passed=0 failed=1")
                round_record["evaluate"] = evaluate_record
                evaluate_ok = evaluate_ok and evaluate_record["exit"] == 0
                if round_index == 1:
                    record["phases"]["evaluate"] = evaluate_record
                if args.dataset == "qwen" and evaluate_record["exit"] == 0:
                    check_qwen_round(probe_root, round_record, evaluate_record, record["optimizer"])
            write_json(evidence / "record.json", record)

        provider_sampler_stop.set()
        for thread in provider_sampler_threads:
            thread.join(timeout=2)
        record["resources"] = {
            "providers": {identity: summarize_samples(samples)
                          for identity, samples in provider_samples.items()},
        }
        if args.verify_repeat > 1:
            parameter_digests = {item.get("parameter_digest") for item in round_results}
            result_digests = {item.get("result_digest") for item in round_results}
            stable = len(parameter_digests) == 1 and all(parameter_digests)
            fresh = len(result_digests) == args.verify_repeat and all(result_digests)
            record["phases"]["coldWarm"] = {
                "rounds": len(round_results),
                "parameterDigest": next(iter(parameter_digests))
                    if len(parameter_digests) == 1 else None,
                "parameterDigestStable": stable,
                "distinctResultDigests": len(result_digests),
                "note": "every round carries a fresh request id, so encoded result "
                        "digests differ; equal parameter digests prove the same "
                        "trained parameters from a fresh initial state and cursor",
            }
            if args.dataset == "qwen":
                request_ids = {item.get("training_request_id") for item in round_results}
                optimizers = {item.get("optimizer_digest") for item in round_results}
                same_optimizer = (optimizers == {None} if record["optimizer"] != "adamw" else
                                  len(optimizers) == 1 and all(optimizers))
                record["phases"]["coldWarm"].update({
                    "distinctRequestIds": len(request_ids),
                    "optimizerDigestStable": same_optimizer if record["optimizer"] == "adamw" else None,
                })
                if (not same_optimizer or len(request_ids) != args.verify_repeat or
                        not all(request_ids)):
                    verify_ok = False
            if not stable or not fresh:
                verify_ok = False
            # Keep the first round's flat summary keys for existing readers.
            record["phases"]["verify"]["checks"] = [
                line for item in round_results for line in item["checks"]]
            if args.dataset in ("digits", "qwen"):
                record["phases"]["verify"]["checks"] += [
                    line for item in round_results
                    for line in item.get("evaluate", {}).get("checks", [])]
                record["phases"]["verify"]["evaluation_exit"] = (
                    0 if all(item.get("evaluate", {}).get("exit") == 0
                             for item in round_results) else 1)
                record["phases"]["verify"]["evaluation_seconds"] = round(sum(
                    item.get("evaluate", {}).get("seconds", 0.0) for item in round_results), 3)
            record["phases"]["verify"]["rounds"] = len(round_results)
        if args.gradient_trace:
            read_cs("csAfter")
        after = forwarding_snapshot("after")
        record["phases"]["topology"]["links"] = star["check"](star_config, before, after)
        write_json(evidence / "record.json", record)
        for item in round_results:
            summary = {key: item[key] for key in ("round", "cold", "seconds", "exit", "timeout",
                                                  "requester") if key in item}
            summary["checks"] = [line for line in item["checks"]
                                 if line.startswith(("REPORT", "FAILURE"))]
            for phase in ("resume", "cli"):
                if phase in item:
                    follow_up = item[phase]
                    summary[phase] = {key: follow_up[key] for key in (
                        "pid", "exit", "seconds", "restored_version", "matchesSdk")
                        if key in follow_up}
                    summary[phase]["checks"] = [line for line in follow_up["checks"]
                                               if line.startswith(("REPORT", "FAILURE"))]
            print(json.dumps(summary, indent=2, sort_keys=True))
            if "evaluate" in item:
                print(json.dumps({"round": item["round"],
                                  "evaluate": {key: item["evaluate"][key]
                                               for key in ("seconds", "exit", "report")}},
                                 indent=2, sort_keys=True))
        return 0 if (verify_ok and evaluate_ok) else 1
    except BaseException:
        record["error"] = traceback.format_exc()
        record["log_tails"] = {
            log.name: "\n".join(log.read_text(errors="replace").splitlines()[-40:])
            for _process, _handle, log, label in processes if label != "nfd.router" and log.exists()}
        print(record["error"], file=sys.stderr)
        raise
    finally:
        provider_sampler_stop.set()
        for thread in provider_sampler_threads:
            thread.join(timeout=2)
        cleanup = {"processes": []}
        for process, handle, log, label in reversed(processes):
            status = process.poll()
            forced = False
            if status is None:
                process.terminate()
                try:
                    status = process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    forced = True
                    process.kill()
                    status = process.wait(timeout=5)
            handle.close()
            cleanup["processes"].append({"label": label, "pid": process.pid,
                                         "forced": forced, "exit": status, "log": str(log)})
            if label == "nfd.router":
                trace.update(exit=status, forced=forced)
                try:
                    finish_gradient_trace(trace, log)
                except OSError as error:
                    trace["error"] = str(error)
        if ndn_started:
            try:
                ndn.stop()
            except Exception as error:  # recorded, never hidden
                cleanup["stop_error"] = str(error)
        try:
            Minindn.cleanUp()
        except Exception as error:
            cleanup["cleanup_error"] = str(error)
        cleanup["sockets"] = sorted(str(path) for path in Path("/run/nfd").glob("*.sock")
                                    if path.exists()) if Path("/run/nfd").is_dir() else []
        removed_sockets = []
        for node in record.get("topology_nodes", []):
            socket = Path("/run/nfd") / f"{node}.sock"
            if socket.exists():
                socket.unlink()
                removed_sockets.append(str(socket))
        cleanup["removed_sockets"] = removed_sockets
        cleanup["remaining_sockets"] = [node for node in record["topology_nodes"]
                                        if (Path("/run/nfd") / f"{node}.sock").exists()]
        cleanup["leftover_processes"] = subprocess.run(
            ["pgrep", "-af", "^([^ ]*/)?(di-native-provider|App_ServiceController|"
                              "DI_NativeArtifactAuthority|DI_NativeRequester|"
                              "di-training-probe)( |$)"], stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL).stdout.decode(errors="replace").splitlines()
        cleanup["nfd_processes"] = subprocess.run(
            ["pgrep", "-ax", "nfd"], stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL).stdout.decode(errors="replace").splitlines()
        record["cleanup"] = cleanup
        failed = sys.exc_info()[0] is not None
        try:
            write_json(evidence / "record.json", record)
        except OSError as error:
            if not failed:
                raise
            print(f"could not record cleanup: {error}", file=sys.stderr)
        cleanup_failed = any(cleanup.get(key) for key in ("cleanup_error", "stop_error",
                                                         "remaining_sockets", "nfd_processes",
                                                         "leftover_processes"))
        if not failed and args.gradient_trace and not trace["complete"]:
            raise RuntimeError("incomplete router Forwarder log, see evidence/record.json")
        if not failed and (cleanup_failed or any(item["forced"] or item["exit"] != 0
                                                 for item in cleanup["processes"])):
            raise RuntimeError("installed training cleanup failed, see evidence/record.json")
        if not args.keep_work_root:
            shutil.rmtree(work, ignore_errors=True)
            record["cleanup"]["work_root_removed"] = not work.exists()


if __name__ == "__main__":
    raise SystemExit(main())
