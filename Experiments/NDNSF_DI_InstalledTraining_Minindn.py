#!/usr/bin/env python3
"""Run the installed DI training probe over the maintained star MiniNDN topology.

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
import os
import shlex
import shutil
import signal
import sqlite3
import subprocess
import sys
import time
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


def policy_text(controller: str, authority: str, user: str, provider: str, service: str,
                grant_services: tuple[str, ...] = ()) -> str:
    """Controller policy for this deployment.

    `grant_services` carries every additional service the probe's printed steps
    require.  The installed Provider's readiness gate needs provider permission
    for the served service *and* for the execution-lease service once it runs
    `--selection-provisioned`, and the requester reaches that lease service
    through the same policy; the maintained native deployment preparation
    (`Experiments/prepare-native-deployment.py`) grants it the same way.
    """
    provider_services = "\n  ".join([service, PROBE_SERVICE_PROBE, *grant_services])
    user_services = "\n  ".join([service, PROBE_SERVICE_PROBE, AUTHORITY_SERVICE,
                                 *grant_services])
    return (
        f"name {controller}/NDNSF/ControllerPolicy/v1\n\n"
        "provider-policies\n{\n"
        f" provider-policy\n {{\n  for {authority}\n  allow {{ {AUTHORITY_SERVICE} }}\n }}\n"
        f" provider-policy\n {{\n  for {provider}\n  allow {{ {provider_services} }}\n }}\n"
        "}\n\n"
        "user-policies\n{\n"
        f" user-policy\n {{\n  for {user}\n  allow {{ {user_services} }}\n }}\n"
        "}\n")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", type=Path, default=Path("/usr/local"))
    parser.add_argument("--work-root", type=Path, required=True)
    parser.add_argument("--topology", type=Path,
                        default=ROOT / "Experiments/Topology/qwen-cpu-star.conf")
    parser.add_argument("--namespace", default="/example/hello")
    parser.add_argument("--service", default=PROBE_SERVICE)
    parser.add_argument("--steps", type=int, default=4)
    parser.add_argument("--run-for-ms", type=int, default=900000)
    parser.add_argument("--startup-timeout", type=float, default=120.0)
    parser.add_argument("--verify-timeout", type=float, default=900.0)
    parser.add_argument("--keep-work-root", action="store_true")
    parser.add_argument("--actor-log", default="*=NONE",
                        help="NDN_LOG for the Provider and the probe (diagnostics only)")
    parser.add_argument("--actor-env", action="append", default=[], metavar="NAME=VALUE",
                        help="extra environment variable for every started node "
                             "(diagnostics only, e.g. NDNSF_TIMELINE_TRACE=1)")
    parser.add_argument("--no-hide-source-tree", action="store_true")
    args = parser.parse_args(argv)
    actor_env: dict[str, str] = {}
    for item in args.actor_env:
        name, separator, value = item.partition("=")
        if not separator or not name:
            raise SystemExit(f"--actor-env expects NAME=VALUE, got: {item}")
        actor_env[name] = value

    if os.geteuid() != 0:
        raise SystemExit("MiniNDN requires root; run this launcher with sudo -E")
    prefix = args.prefix.resolve()
    probe = prefix / "libexec/ndnsf-tests/di-training-probe"
    provider_binary = prefix / "bin/di-native-provider"
    controller_binary = prefix / "bin/App_ServiceController"
    authority_binary = prefix / "bin/DI_NativeArtifactAuthority"
    for binary in (probe, provider_binary, controller_binary, authority_binary):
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

    work = args.work_root.resolve()
    work.mkdir(parents=True, exist_ok=True, mode=0o700)
    probe_root = work / "probe"
    evidence = work / "evidence"
    evidence.mkdir(parents=True, exist_ok=True)
    bootstrap = work / "bootstrap"
    authority_dir = work / "authority"
    requester_dir = work / "requester"
    provider_dir = work / "provider"
    for directory in (authority_dir, requester_dir, provider_dir):
        directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    homes = {node: work / "homes" / node for node in ("router", "requester", "provider0")}

    record: dict = {"schema": "ndnsf-di-installed-training-minindn-v1",
                    "prefix": str(prefix), "work_root": str(work),
                    "topology": str(topology), "topology_sha256": digest_bytes(topology.read_bytes()),
                    "namespace": namespace, "service": service, "steps": args.steps,
                    "identities": {"controller": controller, "authority": authority,
                                   "requester": user, "provider": provider, "group": group},
                    "phases": {}}
    record["diagnostics"] = {"actor_log": args.actor_log, "actor_env": dict(actor_env)}

    # 1. Probe material (no actors required; its digests bind the deployment configuration).
    started = time.monotonic()
    prepared = run([str(probe), "prepare", "--work-root", str(probe_root),
                    "--requester-identity", user, "--provider-identity", provider],
                   cwd=work, timeout=300)
    prepare_text = prepared.stdout.decode(errors="replace")
    (evidence / "probe-prepare.log").write_text(prepare_text, encoding="utf-8")
    record["phases"]["prepare"] = {
        "seconds": round(time.monotonic() - started, 3),
        "exit": prepared.returncode,
        "lines": [line for line in prepare_text.splitlines()
                  if line.startswith(("PROGRAM_DIGEST", "LAYOUT_DIGEST", "INITIALIZER_DIGEST",
                                      "FROZEN_BASE_DIGEST", "TRAINING_SOURCE_DIGEST",
                                      "TRAINING_GRAPH_DIGEST", "PREDICTION_SOURCE_DIGEST",
                                      "PREDICTION_GRAPH_DIGEST", "SHARD", "SUPPORTED_STEPS",
                                      "PROVIDER_ARG", "PROVIDER_NOTE", "CONTROLLER_GRANT_SERVICE",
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

    provider_arguments: list[str] = []
    skip_next = False
    for line in prepare_text.splitlines():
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
        provider_arguments.append(option)
        if len(tokens) > 1:
            provider_arguments.append(tokens[1])
    manifest = json.loads((probe_root / "probe-manifest.json").read_text())
    train_catalog = json.loads(Path(manifest["training_catalog"]).read_text())
    predict_catalog = json.loads(Path(manifest["prediction_catalog"]).read_text())
    manifest_digests = [train_catalog["source"]["model_manifest_digest"],
                        predict_catalog["source"]["model_manifest_digest"]]
    # The deployment admits exactly the budgets the probe's own catalogs declare.
    max_source_bytes = max(catalog["recipe"]["max_source_bytes"]
                           for catalog in (train_catalog, predict_catalog))
    max_assembled_bytes = max(catalog["recipe"]["max_assembled_bytes"]
                              for catalog in (train_catalog, predict_catalog))

    # 2. Credentials and configuration files.
    identities = [controller, authority, user, provider]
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
    owner = {"router": {controller, authority}, "requester": {user}, "provider0": {provider}}
    default_identity = {"router": controller, "requester": user, "provider0": provider}
    record["homes"] = [clone_home(bootstrap, homes[node], owner[node], ndnsec,
                                  default_identity[node]) for node in sorted(homes)]
    for node, home in homes.items():
        write_text(home / ".ndn" / "client.conf", f"transport=unix:///run/nfd/{node}.sock\n")

    authority_private, authority_public = ed25519_keypair(authority_dir, "authority")
    requester_private, requester_public = ed25519_keypair(requester_dir, "requester")
    recipient_private, recipient_public = ed25519_keypair(provider_dir, "recipient")
    offer_private, offer_public = ed25519_keypair(provider_dir, "offer")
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
    write_text(policy, policy_text(controller, authority, user, provider, service,
                                   tuple(grant_services)))

    provider_signing_key = provider + "/KEY/" + ECDSA_SIGNING_KEY_ID
    provider_certificate, provider_key_prefix = certificate_names(
        bootstrap, provider_signing_key, ndnsec)
    if provider_key_prefix != provider_signing_key:
        raise SystemExit(f"provider signing key prefix mismatch: {provider_key_prefix}")
    offer_key_id = public_key_id(offer_public)
    candidate_id = hashlib.sha256(f"installed-training-probe:{work}".encode()).hexdigest()
    candidate_digest = "sha256:" + candidate_id
    offer_policy = {
        "schema": "spec180-provider-offer-trust-v1",
        "candidateId": candidate_id,
        "candidateDigest": candidate_digest,
        "trustSchema": group + "/trust",
        "entries": [{
            "provider": provider,
            "service": service,
            "keyLocatorPrefix": provider_key_prefix,
            "signerKeyId": offer_key_id,
            "certificateName": provider_certificate,
        }],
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
            "recipient_public_key_files": {provider: str(recipient_public)},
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
            "public_key_files": {offer_key_id: str(offer_public)},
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
            "provider_names": [provider],
        },
    }
    requester_config_path = requester_dir / "requester.json"
    write_json(requester_config_path, requester_config, 0o600)

    # The installed Provider resolves its protected-grant credentials from a
    # trust-root registry that sits beside the authority public-key hint, and it
    # reads the referenced key relative to the registry's grandparent directory.
    provider_authority_hint = provider_dir / "authority-public.pem"
    shutil.copyfile(authority_public, provider_authority_hint)
    registry_key = work / "authority-public.pem"
    shutil.copyfile(authority_public, registry_key)
    write_json(provider_dir / "trust-root-registry-v1.json", {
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

    recipient_map = provider_dir / "recipient-key-map.json"
    write_json(recipient_map, {provider: str(recipient_private)}, 0o600)
    controller_certificate = work / "certs" / "controller-certificate.cert"
    shutil.copyfile(cert_files[controller]["rsa"], controller_certificate)
    statistics_path = evidence / "provider-statistics.jsonl"
    local_provider_arguments = [
        "--provider", provider, "--service", service, "--group", group,
        "--controller", controller, "--trust-schema", str(trust_schema),
        "--selection-offer-key-file", str(offer_private),
        "--statistics-file", str(statistics_path),
        "--run-for-ms", str(args.run_for_ms),
    ] + provider_arguments
    local_provider_config = {
        "schema": "ndnsf-di-local-provider-v1",
        "credential_home": str(homes["provider0"]),
        "client_transport": "unix:///run/nfd/provider0.sock",
        "controller_certificate_file": str(controller_certificate),
        "grant_authority_public_key_file": str(provider_authority_hint),
        "recipient_key_map_file": str(recipient_map),
        "arguments": local_provider_arguments,
    }
    local_provider_path = provider_dir / "local-provider.json"
    write_json(local_provider_path, local_provider_config, 0o600)
    record["provider_arguments"] = local_provider_arguments
    record["controller_grant_services"] = grant_services
    record["configuration"] = {
        "authority": str(authority_config_path), "requester": str(requester_config_path),
        "local_provider": str(local_provider_path), "policy": str(policy),
        "trust_schema": str(trust_schema), "model_manifest_digests": manifest_digests,
        "offer_key_id": offer_key_id, "candidate_digest": candidate_digest,
        "max_source_bytes": max_source_bytes, "max_assembled_bytes": max_assembled_bytes,
    }

    # 3. Star MiniNDN topology with the maintained route management.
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

    def start(node: str, label: str, command: str, env: dict):
        log = evidence / f"{label}.log"
        handle = log.open("wb")
        process = getPopen(ndn.net[node], command, envDict=env, shell=True,
                           stdout=handle, stderr=subprocess.STDOUT)
        processes.append((process, handle, log, label))
        return process, log

    def nfdc(node: str, arguments: list[str]) -> str:
        result = getPopen(ndn.net[node], ["nfdc", *arguments],
                          envDict={"NDN_CLIENT_TRANSPORT": f"unix:///run/nfd/{node}.sock",
                                   "PATH": "/usr/local/bin:/usr/bin:/bin"},
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        stdout, stderr = result.communicate(timeout=30)
        if result.returncode != 0:
            raise RuntimeError(f"nfdc {' '.join(arguments)} failed on {node}: "
                               f"{stderr.decode(errors='replace')}")
        return stdout.decode(errors="replace")

    def forwarding_snapshot(phase: str) -> dict:
        snapshot = {}
        for node in sorted(host.name for host in ndn.net.hosts):
            snapshot[node] = {
                "face": nfdc(node, ["face", "list"]),
                "route": nfdc(node, ["route", "list"]),
                "fib": nfdc(node, ["fib", "list"]),
                "strategy": nfdc(node, ["strategy", "list"]),
            }
        write_json(evidence / f"forwarding-{phase}.json", snapshot)
        return snapshot

    try:
        ndn.start()
        ndn_started = True
        AppManager(ndn, ndn.net.hosts, Nfd, csSize=1000, logLevel="INFO")
        # The installed NdnRoutingHelper parses a link's routing cost with int(),
        # which rejects the maintained 0.05ms star delay. Normalize only that
        # cost input; the created links keep the topology's netem delay.
        routing_costs = {}
        for source, destination, params in ndn.net.topo.links(withInfo=True):
            declared = str(params.get("delay", "1ms"))
            try:
                int(declared.replace("ms", ""))
                routing_costs[f"{source}-{destination}"] = declared
            except ValueError:
                params["delay"] = "1ms"
                routing_costs[f"{source}-{destination}"] = f"{declared} -> 1ms (cost only)"
        record["routing_costs"] = routing_costs
        record["link_qdisc"] = {
            node: getPopen(ndn.net[node], ["tc", "qdisc", "show"], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT).communicate(timeout=30)[0].decode(errors="replace")
            for node in sorted(host.name for host in ndn.net.hosts)}
        routing = NdnRoutingHelper(ndn.net, Nfdc.PROTOCOL_UDP, "link-state")
        routing.addOrigin([ndn.net["router"]], [controller, controller + "/KEY",
                                                authority, authority + "/KEY"])
        routing.addOrigin([ndn.net["requester"]], [user, user + "/KEY"])
        routing.addOrigin([ndn.net["provider0"]], [provider, provider + "/KEY"])
        routing.addOrigin([ndn.net["requester"], ndn.net["provider0"]], [group])
        routing.calculateRoutes()
        time.sleep(2.0)
        configure_prefix_roles(ndn, actors=[controller, authority, user, provider],
                               groups=[group], data_roots=[namespace],
                               receipt=evidence / "prefix-role-strategies.json")
        record["phases"]["topology"] = {"started": True, "nodes": record["topology_nodes"]}
        forwarding_snapshot("before")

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
            f"--ensure-identities {shlex.quote(','.join([authority, provider, user]))} "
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

        # 5. Installed Provider with the arguments the probe printed.
        provider_command = (f"exec {shlex.quote(str(provider_binary))} "
                            f"--config {shlex.quote(str(local_provider_path))}")
        provider_process, provider_log = start("provider0", "provider", provider_command,
                                               node_env("provider0", homes["provider0"],
                                                        log=args.actor_log))
        ready = wait_for_provider_ready(provider_process, provider_log, statistics_path,
                                        args.startup_timeout)
        record["phases"]["provider"] = {"log": str(provider_log), "ready": ready,
                                        "statistics": str(statistics_path)}

        # 6. Probe verify on the requester node, outside the source checkout.
        verify_command = [str(probe), "verify", "--work-root", str(probe_root),
                          "--requester-config", str(requester_config_path),
                          "--steps", str(args.steps)]
        verify_env = node_env("requester", homes["requester"], log=args.actor_log)
        inner = ("cd " + shlex.quote(str(work)) + " && exec " +
                 " ".join(shlex.quote(item) for item in verify_command))
        if not args.no_hide_source_tree:
            inner = ("mount -t tmpfs tmpfs " + shlex.quote(str(ROOT)) + " && " + inner)
            verify_command = ["unshare", "--mount", "--propagation", "private", "bash", "-c", inner]
        else:
            verify_command = ["bash", "-c", inner]
        verify_started = time.monotonic()
        verify = getPopen(ndn.net["requester"], verify_command, envDict=verify_env,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            output, _ = verify.communicate(timeout=args.verify_timeout)
        except subprocess.TimeoutExpired:
            verify.kill()
            output, _ = verify.communicate()
            record["phases"]["verify"] = {"timeout": True}
        verify_text = output.decode(errors="replace")
        (evidence / "probe-verify.log").write_text(verify_text, encoding="utf-8")
        record["phases"].setdefault("verify", {})
        record["phases"]["verify"].update({
            "seconds": round(time.monotonic() - verify_started, 3),
            "exit": verify.returncode,
            "checks": [line for line in verify_text.splitlines()
                       if line.startswith(("CHECK ", "REPORT", "NOTE "))],
            "source_tree_hidden": not args.no_hide_source_tree,
        })
        forwarding_snapshot("after")
        write_json(evidence / "record.json", record)
        print(json.dumps(record["phases"]["verify"], indent=2, sort_keys=True))
        return 0 if verify.returncode == 0 else 1
    except BaseException:
        record["error"] = traceback.format_exc()
        record["log_tails"] = {
            log.name: "\n".join(log.read_text(errors="replace").splitlines()[-40:])
            for _process, _handle, log, _label in processes if log.exists()}
        print(record["error"], file=sys.stderr)
        raise
    finally:
        cleanup = {"processes": []}
        for process, handle, log, label in reversed(processes):
            status = process.poll()
            if status is None:
                process.terminate()
                try:
                    status = process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    status = process.wait(timeout=5)
            handle.close()
            cleanup["processes"].append({"label": label, "exit": status, "log": str(log)})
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
        cleanup["leftover_processes"] = subprocess.run(
            ["pgrep", "-af", "di-native-provider|App_ServiceController|DI_NativeArtifactAuthority|"
                              "di-training-probe|minindn"], stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL).stdout.decode(errors="replace").splitlines()
        cleanup["nfd_processes"] = subprocess.run(
            ["pgrep", "-af", "nfd"], stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL).stdout.decode(errors="replace").splitlines()
        record["cleanup"] = cleanup
        try:
            write_json(evidence / "record.json", record)
        except Exception:
            pass
        if not args.keep_work_root:
            shutil.rmtree(work, ignore_errors=True)
            record["cleanup"]["work_root_removed"] = not work.exists()


if __name__ == "__main__":
    raise SystemExit(main())
