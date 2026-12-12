#!/usr/bin/env python3
"""Exercise installed GGUF Requester, Authority and Providers across MiniNDN."""

import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shlex
import shutil
import signal
import sqlite3
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tests/standalone"))
from di_native_fixture import adapter_descriptor, canonical_bytes, digest, fixture_path, model_descriptor

BACKEND = "deepseek-v41-gguf-cpu"
ABI = "ndnsf-deepseek-v41-gguf-cpu-v1"
MODEL_FAMILY = "DeepSeekGgufFixture"
BASE = "/example/hello"
GROUP = BASE + "/group"
SERVICE = "/Inference/NativeStream"
ACTORS = {"controller": "requester", "authority": "requester", "user": "requester",
          "provider": "provider0", "provider2": "provider1"}
ROLES = {"provider": "Stage0", "provider2": "Stage1"}
TOPOLOGY = ROOT / "tests/minindn/fixtures/spec273-gguf.conf"


def sha(data):
    return "sha256:" + hashlib.sha256(data).hexdigest()


def save(path, value):
    path.write_bytes(canonical_bytes(value) + b"\n")


def invoke(args, env, *, data=None):
    return subprocess.run(args, input=data, env=env, check=True, capture_output=True,
                          timeout=30).stdout


def prepare_model(work, commands, env):
    model = work / "model"
    invoke([commands["fixture"], model], env)
    # Exercise a full block and a short final block without changing model weights.
    with (model / "weights.gguf").open("ab") as stream:
        stream.write(bytes(range(256)) * 4096)
    inputs = [model / filename for filename in ("metadata.gguf", "weights.gguf", "output.gguf")]
    index = model / "material-index.json"
    index.write_bytes(invoke([commands["index"], *inputs], env))
    roles = model / "role-materials.json"
    roles.write_bytes(invoke([commands["index"], "--roles-from-index", index], env))
    invoke([commands["index"], "--verify", index, roles], env)
    pin = digest(json.loads(index.read_bytes()))
    graph = digest({"schema": "ndnsf-di-deepseek41-gguf-text-graph-v1",
                    "materialIndexDigest": pin})
    manifest = digest({"fixture": "spec273-three-layer", "source": pin})
    profile = digest("spec273-three-layer-artifact")
    schema = digest("spec273-stage-fixture")
    adapter = adapter_descriptor("deepseek-v41", "1", schema, ABI, ["gguf"], ["task"],
                                 [BACKEND], ["float32"], *([schema] * 6), True, True)
    descriptor = model_descriptor("/Model/" + MODEL_FAMILY, pin, schema, graph,
                                  "gguf", "float32", adapter, "spec273-fixture")
    resource = {"backends": [BACKEND], "weight_bytes": 1 << 20, "workspace_bytes": 0,
                "kv_bytes": 0, "activation_bytes": 0, "transient_bytes": 0, "safety_margin": 1.0}
    catalog = {"schema": "ndnsf-di-native-request-catalog-v1", "model": descriptor,
               "source": {"data_name": BASE + "/user/model/gguf-fixture/v=1", "digest": pin,
                          "model_manifest_digest": manifest, "canonical_graph_digest": graph,
                          "gguf_material_index": str(index), "gguf_role_index": str(roles),
                          "gguf_metadata_directory": str(model)},
               "splitter": {"kind": "DEEPSEEK_V41_GGUF", "roles": list(ROLES.values()), "cuts": [2],
                            "resources_by_role": {role: resource for role in ROLES.values()}},
               "recipe": {"artifact_profile_digest": profile, "backend_abi": ABI,
                          "quantization": "iq2-xxs-iq4-nl", "protection_epoch": "epoch-1"},
               "input_format": "OPAQUE", "max_payload_bytes": 4096}
    limits = dict(context_tokens=8, state_bytes=1 << 20, host_expert_cache_bytes=1 << 20,
                  expert_workspace_bytes=4 << 20, layer_workspace_bytes=4 << 20,
                  attention_workspace_bytes=4 << 20, index_workspace_bytes=4 << 20,
                  compressor_workspace_bytes=4 << 20, edge_workspace_bytes=4 << 20,
                  threads=2, expert_tier="host")
    return model, catalog, {"ggufBackendAbi": ABI, "ggufModelManifestDigest": manifest,
                            "ggufMaterialIndexDigest": pin, "ggufMaterialIndex": str(index),
                            "ggufRoleIndex": str(roles), "ggufShardDirectory": str(model),
                            "ggufCpuLimits": canonical_bytes(limits).decode("utf-8")}


def stage_model(destination, model, catalog, config, commands, env):
    command = [commands["index"], "--pipeline-material", config]
    stage = [commands["index"], "--stage-pipeline-material", config]
    plan = json.loads(invoke(command, env))
    expected = {
        "Stage0": (0, 2, ["metadata.gguf", "weights.gguf"]),
        "Stage1": (2, 3, ["metadata.gguf", "output.gguf", "weights.gguf"]),
    }
    if (plan["schema"] != "ndnsf-di-gguf-pipeline-staging-v1"
            or plan["materialIndexDigest"] != catalog["source"]["digest"]
            or plan["modelManifestDigest"] != catalog["source"]["model_manifest_digest"]
            or plan["stagedMaterialVerified"]
            or [row["role"] for row in plan["roles"]] != list(expected)):
        raise RuntimeError("GGUF fixture staging plan identity mismatch")

    destination.mkdir()
    for row in plan["roles"]:
        role = row["role"]
        begin, end, names = expected[role]
        source_bytes = sum((model / name).stat().st_size for name in names)
        if (row["layerBegin"], row["layerEnd"], row["shards"], row["sourceBytes"]) != (
                begin, end, names, source_bytes):
            raise RuntimeError(f"GGUF fixture staging closure mismatch for {role}")
        directory = destination / role
        published = json.loads(invoke([*stage, role, model, directory], env))
        result = json.loads(invoke([*command, role, directory], env))
        if published != result or result != dict(plan, roles=[row], stagedMaterialVerified=True):
            raise RuntimeError(f"GGUF fixture staged material mismatch for {role}")
        if sorted(path.name for path in directory.iterdir()) != names or any(
                sha((directory / name).read_bytes()) != sha((model / name).read_bytes())
                for name in names):
            raise RuntimeError(f"GGUF fixture staged bytes mismatch for {role}")

    def expect_stage_failure(args, error, stage_env=env):
        rejected = subprocess.run([*stage, *args], env=stage_env,
                                  capture_output=True, timeout=30)
        if (rejected.returncode != 1 or rejected.stdout or
                not rejected.stderr.startswith(error)):
            raise RuntimeError(f"GGUF staging did not report {error!r}: {rejected.stderr!r}")

    expect_stage_failure(["Stage0", model, destination / "Stage0"],
                         b"GGUF_STAGE_DESTINATION_EXISTS:")
    expect_stage_failure(["Stage0", model, destination / "over-budget"],
                         b"GGUF_STAGE_DISK_BUDGET:",
                         dict(env, NDNSF_DISK_RESERVE_BYTES=str((1 << 64) - 1)))
    damaged = destination.parent / "damaged-source"
    shutil.copytree(model, damaged)
    with (damaged / "weights.gguf").open("r+b") as stream:
        stream.seek(-1, os.SEEK_END)
        last = stream.read(1)
        stream.seek(-1, os.SEEK_END)
        stream.write(bytes([last[0] ^ 1]))
    expect_stage_failure(["Stage0", damaged, destination / "damaged"],
                         b"GGUF_BLOCK_DIGEST_MISMATCH:")
    if sorted(path.name for path in destination.iterdir()) != sorted(expected):
        raise RuntimeError("GGUF failed staging left partial material")

    missing = subprocess.run([*command, "Stage1", destination / "Stage0"], env=env,
                             capture_output=True, timeout=30)
    if missing.returncode != 1 or b"GGUF_OPEN_FAILED:" not in missing.stderr or (
            b"output.gguf" not in missing.stderr or missing.stdout):
        raise RuntimeError("GGUF fixture accepted the wrong stage's shard closure")
    unknown = subprocess.run([*command, "Stage2", destination / "Stage0"], env=env,
                             capture_output=True, timeout=30)
    if unknown.returncode != 1 or unknown.stderr != b"GGUF_PIPELINE_ROLE_UNKNOWN\n" or unknown.stdout:
        raise RuntimeError("GGUF fixture accepted an undeclared stage")
    return plan


def generate_ed25519_keys(directory, name, env):
    private, public = (directory / f"{name}-{suffix}.pem" for suffix in ("private", "public"))
    invoke(["openssl", "genpkey", "-algorithm", "ED25519", "-out", private], env)
    public.write_bytes(invoke(["openssl", "pkey", "-in", private, "-pubout"], env))
    return private, public


def prepare_actor_credentials(work, env, fixture, *, base=BASE, actors=ACTORS):
    """Create isolated actor stores, trust roots and the grant-authority keys."""
    (work / "shared").mkdir()
    bootstrap = work / "bootstrap"
    (bootstrap / "home").mkdir(parents=True)
    boot = fixture["actor_environment"](env, bootstrap)
    identities = [base + "/" + actor for actor in actors]
    root_cert = fixture["provision_actor_identities"](work, boot, identities)
    trust = fixture["actor_trust_schema"](identities)
    environments = {}
    for actor, identity in zip(actors, identities):
        directory = work / actor
        store = directory / "store"
        shutil.copytree(bootstrap, store)
        with sqlite3.connect(store / "pib/pib.db") as db:
            db.execute("UPDATE tpmInfo SET tpm_locator=?", ("tpm-file:" + str(store / "tpm"),))
        fixture["remove_private_keys_except"](store, [identity])
        environments[actor] = fixture["actor_environment"](env, store)
        invoke(["ndnsec", "set-default", identity], environments[actor])
        (directory / "root.cert").write_bytes(root_cert)
        (directory / "trust-schema.conf").write_text(trust)
    shutil.rmtree(bootstrap)
    controller_state = work / "controller/generation.state"
    environments["controller"] = fixture["controller_environment"](
        env, work / "controller/store")
    environments["controller"]["NDNSF_CONTROLLER_GENERATION_STATE"] = str(controller_state)
    environments["authority"]["NDNSF_CONTROLLER_GENERATION_STATE"] = str(controller_state)
    authority_private, authority_public = generate_ed25519_keys(
        work / "authority", "authority", env)
    requester_private, requester_public = generate_ed25519_keys(
        work / "user", "requester", env)
    content = work / "authority/content.key"
    content.write_bytes(os.urandom(32))
    return {"environments": environments, "identities": identities,
            "rootCert": root_cert, "trust": trust,
            "authorityPrivate": authority_private, "authorityPublic": authority_public,
            "requesterPrivate": requester_private, "requesterPublic": requester_public,
            "contentKey": content}


def prepare_actors(work, catalog, metadata, commands, env, fixture, staging):
    from cryptography.hazmat.primitives.serialization import load_pem_public_key, Encoding, PublicFormat

    credentials = prepare_actor_credentials(work, env, fixture)
    environments = credentials["environments"]
    identity_list = credentials["identities"]
    authority_private, authority_public = (credentials["authorityPrivate"],
                                           credentials["authorityPublic"])
    requester_private, requester_public = (credentials["requesterPrivate"],
                                           credentials["requesterPublic"])
    content = credentials["contentKey"]

    def keys(directory, name):
        return generate_ed25519_keys(directory, name, env)

    profile = catalog["recipe"]["artifact_profile_digest"]
    model_name = catalog["model"]["model_name"]
    manifest = metadata["ggufModelManifestDigest"]
    offer_entries, public_files, recipients = [], {}, {}
    tokenizer = fixture_path("spec175/tiny-causal-lm-v1/standalone/tokenizer.json")
    commands_by_actor = {}
    policy = work / "controller/policy.conf"
    def policy_entry(kind, identity, services):
        return f"{kind}-policy\n{{\n  for {identity}\n  allow\n  {{\n" + (
            "".join(f"    {service}\n" for service in services)) + "  }\n}\n"

    provider_policy = [policy_entry("provider", BASE + "/authority", ["/HELLO"])]
    for actor, role in ROLES.items():
        directory = work / actor
        identity = BASE + "/" + actor
        provider_policy.append(policy_entry("provider", identity, [SERVICE, f"{SERVICE}/ROLE/{role}"]))
        recipient_private, recipient_public = keys(directory, "recipient")
        offer_private, offer_public = keys(directory, "offer")
        recipients[identity] = str(recipient_public)
        signer_key = sha(load_pem_public_key(offer_public.read_bytes()).public_bytes(
            Encoding.Raw, PublicFormat.Raw))
        public_files[signer_key] = str(offer_public)
        cert = fixture["certificate_name"](environments[actor], identity)
        offer_entries.append({"provider": identity, "service": SERVICE,
                              "keyLocatorPrefix": fixture["certificate_key_name"](cert),
                              "signerKeyId": signer_key, "certificateName": cert})
        authority_hint = directory / "authority-public.pem"
        shutil.copyfile(authority_public, authority_hint)
        save(directory / "trust-root-registry-v1.json", {
            "schemaVersion": 1, "status": "CONFIGURED", "artifactPolicyAuthority": {
                "acceptedModelFamilies": [MODEL_FAMILY], "authorityId": BASE + "/authority",
                "grantSchema": "ndnsf-di-key-grant-v1", "keyId": "fixture-gguf-key",
                "protectionEpochs": ["epoch-1"], "publicKeyAlgorithm": "ed25519",
                "publicKeyPath": str(authority_hint.relative_to(work)),
                "publicKeySha256": sha(authority_hint.read_bytes()), "signatureAlgorithm": "ed25519"}})
        recipient_map = directory / "recipient-key-map.json"
        save(recipient_map, {identity: str(recipient_private)})
        environments[actor].update(SPEC181_GRANT_AUTHORITY_PUBLIC_KEY=str(authority_hint),
                                   SPEC181_PROVIDER_RECIPIENT_KEY_MAP=str(recipient_map))
        plan = directory / "plan.json"
        planner = {"schemaVersion": 2, "modelFamily": "deepseek-v41", "modelFormat": "gguf",
                   "plannerKind": "deepseek-v41-gguf-pp", "runtimeBackend": BACKEND,
                   "executionPolicy": "DATA_DRIVEN_V2"}
        save(plan, {"version": 2, "services": [{"service": SERVICE, "model": model_name,
             **planner, "planner": planner, "roles": list(ROLES.values()), "dependencies": []}]})
        service_manifest = directory / "manifest.json"
        save(service_manifest, {"services": [{"name": SERVICE, "model": model_name,
             "roles": [role], "artifacts": [{"artifact": "/Artifact/GgufFixture/" + role,
             "kind": "gguf", "role": role, "backend": BACKEND,
             "metadata": dict(metadata, ggufShardDirectory=str(staging / role))}]}]})
        commands_by_actor[actor] = [commands["provider"], "--plan", plan, "--manifest",
            service_manifest, "--service", SERVICE, "--provider", identity, "--group", GROUP,
            "--controller", BASE + "/controller", "--trust-schema", directory / "trust-schema.conf",
            "--roles", role, "--serve", "--run-for-ms", "120000", "--artifact-cache-dir",
            directory / "cache", "--selection-offer-key-file", offer_private, "--offer-backend",
            BACKEND, "--offer-can-provision", "--offer-has-model", "--tokenizer-json", tokenizer,
            "--statistics-file", directory / "stats.jsonl", "--capture-complete-kv-state",
            "--capture-logits-output", "h.2,pre_mix.2" if role == "Stage0" else "logits"]

    policy.write_text(f"name {BASE}/controller/NDNSF/ControllerPolicy/v1\n"
                      "provider-policies\n{\n" + "".join(provider_policy) + "}\n"
                      "user-policies\n{\n" +
                      policy_entry("user", BASE + "/user", [SERVICE, "/HELLO"]) + "}\n")
    authority_config = work / "authority/authority.json"
    save(authority_config, {"schema": "ndnsf-di-native-authority-v1", "run_for_ms": 120000,
         "permission_bootstrap_ms": 30000, "max_grant_ttl_ms": 90000,
         "authority": {"identity": BASE + "/authority", "service": "/HELLO", "group": GROUP,
         "controller_identity": BASE + "/controller", "requester_identity": BASE + "/user",
         "protection_epoch": "epoch-1", "content_key_id": "fixture-gguf-key",
         "trust_schema_file": "trust-schema.conf", "authority_private_key_file": str(authority_private),
         "requester_public_key_file": str(requester_public), "content_key_file": str(content),
         "allowed_model_manifests": [manifest], "recipient_public_key_files": recipients,
         "publication_sources": {manifest: {"model_name": model_name,
         "model_content_digest": catalog["model"]["content_digest"],
         "canonical_source_digest": metadata["ggufMaterialIndexDigest"],
         "artifact_profile_digest": profile}}}})
    commands_by_actor["controller"] = [commands["controller"], "--controller-prefix",
        BASE + "/controller", "--policy-file", policy, "--trust-schema",
        work / "controller/trust-schema.conf", "--ensure-identities",
        ",".join(identity_list[1:]), "--no-serve-certificates", "--run-for-ms", "120000"]
    commands_by_actor["authority"] = [commands["authority"], "--config", authority_config]

    requester_config = work / "user/requester.json"
    tokenizer_digest = sha(tokenizer.read_bytes())
    options = work / "user/options.json"
    save(options, {"useCache": True, "outputMode": "TOKEN_STREAMING", "maxNewTokens": 3,
                   "eosTokenIds": [1], "tokenizerDigest": tokenizer_digest})
    candidate = digest("spec273-test-admission")
    save(requester_config, {"schema": "ndnsf-di-native-requester-v1", "catalog": catalog,
         "core": {"requester_identity": BASE + "/user", "authority_identity": BASE + "/controller",
                  "group": GROUP, "trust_schema_file": "trust-schema.conf"},
         "grant": {"authority_identity": BASE + "/authority", "authority_service": "/HELLO",
                   "authority_public_key_file": str(authority_public),
                   "requester_private_key_file": str(requester_private), "protection_epoch": "epoch-1"},
         "offer_admission": {"policy": {"schema": "spec180-provider-offer-trust-v1",
             "candidateId": "spec273", "candidateDigest": candidate, "trustSchema": BASE + "/trust",
             "entries": offer_entries}, "public_key_files": public_files, "candidate_digest": candidate},
         "limits": {"bootstrap_ms": 30000, "max_source_bytes": 2 << 20, "max_assembled_bytes": 1 << 20},
         "request": {"service": SERVICE, "task": "task", "generation_mode": "TOKEN_STREAMING",
             "tokenizer_digest": tokenizer_digest, "options_file": str(options),
             "adapter_composition_digest": digest(catalog["model"]["adapter"]),
             "task_descriptor_digest": digest("task"), "input_layout_digest": digest("input-layout"),
             "security_policy_digest": digest("security"), "max_candidates": 1, "max_policy_ms": 1000,
             "provider_names": [BASE + "/" + actor for actor in ROLES],
             "timeout_ms": 25000, "ack_timeout_ms": 4500, "no_progress_ms": 5000},
         "stream_oracle": {"token_ids": [0, 0, 0]}})
    return environments, commands_by_actor, requester_config


def check_live_cancellation(ndn, start, commands, config, model, output, work, receipt, *,
                            actors=ROLES, input_path=None, wait_seconds=20,
                            drain_seconds=12, delay_link=True, exclude_requests=(),
                            after_first_token=False):
    """Cancel a live request after every declared participant entered its coordinator.

    The defaults preserve the Spec 273 toy behavior: the Stage0 link is delayed
    for a bounded observation window and the exact two-role receipt is required.
    Spec 282 passes its actual role map, input bundle and deadlines without
    touching the frozen topology delay.
    """
    result = work / "cancelled.json"
    input_path = input_path or model / "input.bundle"
    roles = tuple(actors)
    if not roles:
        raise RuntimeError("cancellation needs at least one declared role")

    coordinator = re.compile(rb"EPOCH_COORDINATOR_BEGIN[^\n]*requestId=(\S+)")
    token = re.compile(rb"\bphase=tokenEmitted\b[^\n]*\brequestId=(\S+)")

    def read_new_matches(trace, pattern, matches):
        while True:
            offset = trace.tell()
            line = trace.readline()
            if not line.endswith(b"\n"):
                trace.seek(offset)
                return
            match = pattern.search(line)
            if match:
                matches.add(match[1].decode())

    # Exclude already completed requests in case a prior round is still
    # flushing its Provider diagnostics after this probe starts.
    known = set(exclude_requests)

    with ExitStack() as restore:
        provider_logs = [restore.enter_context((output / (actor + ".log")).open("rb"))
                         for actor in roles]
        for trace in provider_logs:
            trace.seek(0, os.SEEK_END)
        seen = [set() for _ in roles]
        if delay_link:
            # Give the test a bounded interval between role admission and completion.
            link, = ndn.net.linksBetween(ndn.net["provider0"], ndn.net["router"])
            for interface in (link.intf1, link.intf2):
                restore.callback(interface.config, bw=1000, delay="0.25ms")
                if any(interface.config(bw=1000, delay="90ms")["tcoutputs"]):
                    raise RuntimeError("could not delay the fixture's Stage0 link")
        process, log = start("user", "cancelled", [commands["requester"], "--config", config,
                             "--input", input_path, "--output", result])
        requester_log = restore.enter_context(log.open("rb")) if after_first_token else None
        emitted = set()
        deadline = time.monotonic() + wait_seconds
        while process.poll() is None and time.monotonic() < deadline:
            for trace, requests in zip(provider_logs, seen):
                read_new_matches(trace, coordinator, requests)
            if requester_log is not None:
                read_new_matches(requester_log, token, emitted)
            fresh = set.intersection(*seen) - known
            if fresh:
                if len(fresh) != 1:
                    raise RuntimeError("cancellation request identity is ambiguous")
                request, = fresh
                if not after_first_token or request in emitted:
                    break
            time.sleep(0.005)
        else:
            if after_first_token:
                raise RuntimeError("request did not reach live token emission at all selected roles")
            raise RuntimeError("request did not enter every native Provider coordinator")
        if process.poll() is not None:
            raise RuntimeError("cancellation request completed before the signal")
        process.send_signal(signal.SIGTERM)
        status = process.wait(timeout=drain_seconds)
        text = log.read_text()
        marker = f"NDNSF_DI_NATIVE_CANCELLATION_RECEIPT requestId={request} "
        records = [line.split(marker, 1)[1] for line in text.splitlines() if marker in line]
        expected = f"expected={len(roles)} fenced={len(roles)} drained={len(roles)}"
        receipt["cancellation"] = dict(requestId=request, exit=status, receipt=records,
                                       outputExists=result.exists(), roles=list(roles),
                                       expectedRoles=len(roles), delayedLink=delay_link,
                                       afterFirstToken=after_first_token)
        if (status != 1 or result.exists() or records != [expected] or
                f"NATIVE_REQUEST_CANCEL_DRAINED request={request}" not in text or
                "NATIVE_REQUEST_INTERRUPTED" not in text):
            raise RuntimeError("stream cancellation did not fence and drain the selected roles")
    return request


def run_minindn_sessions(args, output, work, environments, receipt, *,
                         topology=TOPOLOGY, base=BASE, actors=ACTORS, startup=(),
                         rounds=(), extra_route_prefixes=(), wait_marker=None,
                         cancel=None, cancel_after_rounds=0, verify=None,
                         actor_cleanup_seconds=15, nfd_cleanup_seconds=5,
                         nfd_face_protocol="tcp", nfd_face_permanent=False):
    """Start NFD and the declared actors, run requester rounds, then drain cleanly.

    The optional cancel callback runs before the first round by default; a
    recovery run can place it between admitted rounds with cancel_after_rounds.
    """
    from minindn.apps.app_manager import AppManager
    from minindn.apps.nfd import Nfd
    from minindn.helpers.nfdc import Nfdc
    from minindn.minindn import Minindn
    from minindn.util import getPopen

    with tempfile.TemporaryDirectory(prefix="gguf-nfd-", dir="/tmp") as nfd_root:
        ndn = Minindn(parser=args, topoFile=str(topology), workDir=nfd_root, controller=None)
        if Minindn.ndnSecurityDisabled:
            raise RuntimeError("MiniNDN requires real keychains")
        processes = {}
        manager = None

        def node_command(node, *arguments):
            app = manager[node.name]
            env = dict(os.environ, HOME=str(app.homeDir),
                       NDN_CLIENT_TRANSPORT="unix://" + app.sockFile)
            for name in ("NDN_CLIENT_PIB", "NDN_CLIENT_TPM"):
                env.pop(name, None)
            out, err, code = node.pexec(["timeout", "5", *arguments], env=env)
            if code:
                raise RuntimeError(f"{node.name}: {out}{err}")

        def start(actor, label, arguments):
            node = ndn.net[actors[actor]]
            env = dict(environments[actor], NDN_CLIENT_TRANSPORT="unix://" +
                       manager[node.name].sockFile)
            path = output / f"{label}.log"
            with path.open("wb") as log:
                process = getPopen(node, "exec " + shlex.join(map(str, arguments)),
                                   envDict=env, shell=True, stdout=log, stderr=subprocess.STDOUT)
            processes[label] = process
            return process, path

        def stop(label, child, timeout):
            forced = False
            if child.poll() is None:
                child.send_signal(signal.SIGTERM)
                try:
                    child.wait(timeout=timeout)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.wait(timeout=5)
                    forced = True
            return {"actor": label, "exit": child.returncode, "forced": forced}

        try:
            receipt["boundary"] = "minindn-nfd"
            ndn.start()
            manager = AppManager(ndn, [], Nfd)
            for node in ndn.net.hosts:
                manager.startOnNode(node, csSize=0, logLevel="WARN")
            for node in ndn.net.hosts:
                app = manager[node.name]
                deadline = time.monotonic() + 5
                while not Path(app.sockFile).is_socket():
                    if app.process.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError("MiniNDN NFD socket unavailable on " + node.name)
                    time.sleep(0.025)
                node_command(node, "nfdc", "strategy", "set", base,
                             "/localhost/nfd/strategy/multicast")
                faces = {}
                for interface in node.intfList():
                    if interface.link is None:
                        continue
                    link = interface.link
                    peer = link.intf2 if link.intf1 is interface else link.intf1
                    face = Nfdc.createFace(node, peer.ip, protocol=nfd_face_protocol,
                                           isPermanent=nfd_face_permanent)
                    if str(face) == "-1":
                        raise RuntimeError(f"could not connect {node.name} to {peer.node.name}")
                    faces[peer.node.name] = str(face)
                for prefix in dict.fromkeys((base, *extra_route_prefixes)):
                    for face in faces.values():
                        node_command(node, "nfdc", "route", "add", prefix, face)
                for actor, host in actors.items():
                    if host != node.name:
                        node_command(node, "nfdc", "route", "add", base + "/" + actor,
                                     faces[host] if host in faces else faces["router"])
            for actor, marker, command, timeout in startup:
                receipt["boundary"] = f"{actor}-startup"
                process, path = start(actor, actor, command)
                wait_marker(process, path, marker, timeout=timeout)
            if cancel is not None and (cancel_after_rounds < 0 or
                                       cancel_after_rounds > len(rounds)):
                raise RuntimeError("cancellation position exceeds the declared rounds")
            receipt["rounds"] = []
            cancelled = False
            for index, item in enumerate(rounds):
                if cancel is not None and index == cancel_after_rounds:
                    receipt["boundary"] = "native-cancel"
                    cancel(ndn, start, processes)
                    cancelled = True
                label = item["label"]
                receipt["boundary"] = label
                started = time.monotonic()
                process, path = start(item.get("requester", "user"), label, item["command"])
                code = process.wait(timeout=item.get("timeout", 40))
                row = {"round": label, "exit": code,
                       "wallSeconds": time.monotonic() - started}
                receipt["rounds"].append(row)
                if code:
                    raise RuntimeError(f"requester exited {code}; see {path}")
                if verify is not None:
                    verify(row, process, path, item["result"])
            if cancel is not None and not cancelled:
                receipt["boundary"] = "native-cancel"
                cancel(ndn, start, processes)
        finally:
            cleanup = [stop(label, child, actor_cleanup_seconds)
                       for label, child in reversed(list(processes.items()))]
            if manager is not None:
                for app in manager:
                    label = f"nfd-{app.node.name}"
                    cleanup.append(stop(label, app.process, nfd_cleanup_seconds))
                    path = Path(app.logDir) / app.logFile
                    if path.is_file():
                        shutil.copyfile(path, output / f"{label}.log")
            receipt["cleanup"] = cleanup
            ndn.stop()


def run_network(args, output, work, commands, environments, invocations, config, model,
                fixture, receipt, *, check_cancellation=False):
    oracle = json.loads((model / "oracle.json").read_bytes())

    def verify_round(row, process, path, result_file):
        del process
        final = json.loads(result_file.read_bytes())
        if final.get("tokenIds") != oracle["tokenIds"]:
            raise RuntimeError(f"requester token oracle mismatch: {row['round']}")
        if "NATIVE_STREAM_ORACLE_PASS" not in path.read_text():
            raise RuntimeError(f"requester did not confirm token events: {row['round']}")

    cancelled_request = None

    def cancel(ndn, start, processes):
        nonlocal cancelled_request
        cancelled_request = check_live_cancellation(
            ndn, start, commands, config, model, output, work, receipt)
        del processes["cancelled"]

    def round_command(name):
        result = work / f"{name}.json"
        return {"label": name, "result": result, "timeout": 40,
                "command": [commands["requester"], "--config", config,
                            "--input", model / "input.bundle", "--output", result]}

    startup = [(actor, marker, invocations[actor], 30)
               for actor, marker in (("controller", "ServiceController started"),
                                     ("authority", "NATIVE_GRANT_AUTHORITY_READY"),
                                     ("provider", "NDNSF_DI_NATIVE_PROVIDER_READY"),
                                     ("provider2", "NDNSF_DI_NATIVE_PROVIDER_READY"))]
    run_minindn_sessions(args, output, work, environments, receipt, topology=TOPOLOGY,
                         base=BASE, actors=ACTORS, startup=startup,
                         rounds=[round_command(name) for name in ("first", "repeat")],
                         wait_marker=fixture["wait_marker"],
                         cancel=cancel if check_cancellation else None,
                         verify=verify_round)
    receipt["boundary"] = "actor-cleanup"
    if any(row["forced"] or row["exit"] != 0 for row in receipt["cleanup"]):
        raise RuntimeError("a native actor failed to drain and exit")
    receipt["boundary"] = "protected-handoffs"
    for row in receipt["rounds"]:
        row.update(verify_handoffs(output, row["round"], len(oracle["tokenIds"])))
    if len({row["requestId"] for row in receipt["rounds"]}) != len(receipt["rounds"]):
        raise RuntimeError("request identity repeated across trials")
    receipt["boundary"] = "gguf-work-statistics"
    for actor, role in ROLES.items():
        stats_file = work / actor / "stats.jsonl"
        stats = [json.loads(line) for line in stats_file.read_text().splitlines()]
        requests = {row["requestId"]: row for row in stats if row["type"] == "request"}
        if cancelled_request is not None:
            cancelled = requests.pop(cancelled_request, None)
            if (not cancelled or cancelled["completionAdmitted"] or
                    "CANCELLED_OR_EXPIRED" not in (cancelled.get("failureReason") or "")):
                raise RuntimeError(f"cancelled request reached completion or lacks a fence for {role}")
        if set(requests) != {row["requestId"] for row in receipt["rounds"]}:
            raise RuntimeError(f"missing request work statistics for {role}")
        for request in requests.values():
            work_stats = request["workStatistics"]
            counts = work_stats["counts"]
            layers = (0, 1) if role == "Stage0" else (2,)
            if (not work_stats["complete"] or counts["gguf.routedWeightFilePayloadBytes"] <= 0
                    or counts["gguf.hostToDeviceBytes"] != 0
                    or counts["gguf.deviceToHostBytes"] != 0
                    or work_stats["phases"]["gguf-stage"]["calls"] != len(oracle["tokenIds"])):
                raise RuntimeError(f"wrong CPU GGUF work statistics for {role}")
            for layer in layers:
                name = f"gguf.layer.{layer}"
                if (counts[f"{name}.hostSliceHits"] <= 0 or counts[f"{name}.hostSliceMisses"] <= 0
                        or counts[f"{name}.deviceTripletHits"] != 0
                        or counts[f"{name}.deviceTripletMisses"] != 0):
                    raise RuntimeError(f"wrong expert cache statistics for {role} layer {layer}")
        shutil.copyfile(stats_file, output / (actor + "-statistics.jsonl"))
    receipt["boundary"] = "committed-epoch-observations"
    captures = {}
    for actor, role in ROLES.items():
        destination = output / (actor + "-epoch-capture")
        shutil.copytree(work / actor / "stats.jsonl.kv-complete", destination)
        if cancelled_request is not None:
            for path in destination.glob("*.json"):
                record = json.loads(path.read_bytes())["record"]
                if record["requestId"] == cancelled_request:
                    if record["inferenceEpoch"] != 0:
                        raise RuntimeError(f"cancelled request committed a decode epoch for {role}")
                    path.unlink()
        files = sorted(destination.glob("*.json"))
        if len(files) != len(receipt["rounds"]) * len(oracle["tokenIds"]):
            raise RuntimeError(f"wrong committed-epoch capture count for {role}")
        documents = [json.loads(path.read_bytes()) for path in files]
        if any(doc["schema"] != "ndnsf-di-kv-complete-v1" or
               doc["provider"] != BASE + "/" + actor for doc in documents):
            raise RuntimeError(f"unexpected capture identity for {role}")
        captures[role] = destination
        for doc in documents:
            record = doc["record"]
            row = next(row for row in receipt["rounds"] if row["requestId"] == record["requestId"])
            field = "publishedDataName" if role == "Stage0" else "receivedDataName"
            if record["gguf"][field] != row["activationDataNames"][record["inferenceEpoch"]]:
                raise RuntimeError("candidate record differs from the observed protected object")
    policy, reference = prepare_oracle_comparison(output, oracle, receipt)
    for row in receipt["rounds"]:
        final = output / (row["round"] + ".final.json")
        shutil.copyfile(work / (row["round"] + ".json"), final)
        compared = json.loads(invoke([commands["compare"], policy, reference,
            captures["Stage0"], captures["Stage1"], final, row["requestId"]],
            environments["user"]))
        if not compared["matched"] or compared["matchedEpochs"] != len(oracle["tokenIds"]):
            raise RuntimeError("native candidate comparison missed an epoch")
        row["validatedEpochCaptures"] = compared["matchedEpochs"]
        row["comparisonPolicyDigest"] = compared["policyDigest"]
    first = receipt["rounds"][0]
    verify_oracle_rejections(commands["compare"], policy, reference, captures,
                             output / "first.final.json", first["requestId"],
                             environments["user"], work)


def prepare_oracle_comparison(output, oracle, receipt):
    policy = output / "oracle-policy.json"
    reference = output / "fixture-reference"
    layer_reference = reference / "layers"
    layer_reference.mkdir(parents=True)
    workload = {"promptTokens": oracle["promptTokenIds"], "cut": 2, "context": 8,
                "maxNewTokens": 3, "eosToken": oracle["eosTokenIds"][0]}
    model = receipt["modelManifestDigest"]
    revision = receipt["oracleDigest"][7:47]
    roles = {row["role"]: row for row in receipt["stagingPlan"]["roles"]}
    save(policy, dict(workload, schema="ndnsf-di-gguf-pp-oracle-v1", modelDigest=model,
        sourceRevision=revision, tokenizerDigest=receipt["tokenizerDigest"], vocabularySize=3,
        hiddenSize=32, layerCount=3, minNewTokens=3,
        logitsAbsoluteTolerance=1e-5, stateAbsoluteTolerance=1e-5,
        layerOracle={"expertCount": 2, "topK": 2, "engramLayers": [0], "engramHeads": 1,
                     "engramHeadWidth": 32, "engramRowCount": 7,
                     "routeWeightAbsoluteTolerance": 1e-6, "sharedExpertAbsoluteTolerance": 0,
                     "engramRowsAbsoluteTolerance": 0, "engramOutputAbsoluteTolerance": 0},
        participants=[{"provider": BASE + "/" + actor,
                       "artifactDigest": roles[role]["artifactDigest"]} for actor, role in ROLES.items()]))
    # The fixture admits one token per epoch. Its identity map, bigram multipliers
    # and seven-row zero table make every gathered row and gated output predictable.
    input_tokens = oracle["promptTokenIds"] + oracle["tokenIds"][:-1]
    for epoch, token in enumerate(oracle["tokenIds"]):
        # The fixture's zero attention and FFN projections leave the repeated embedding.
        hidden = ([1.0, 0.0] if epoch else [1.0, -1.0]) + [0.0] * 30
        state_ids = {name: {"role": "Stage0", "rank": 0, "epoch": epoch,
                            "dtype": "float32", "shape": shape}
                     for name, shape in (("h.2", [1, 4, 32]), ("pre_mix.2", [1, 4]))}
        save(reference / f"epoch-{epoch}.json", {
            "schema": "ndnsf-di-deepseek-v41-oracle-capture-v3", "modelDigest": model,
            "sourceRevision": revision, "stateIdentities": state_ids,
            "rounds": [{"tokens": [token], "logits": oracle["logitsByEpoch"][epoch],
                        "states": {"h.2": hidden * 4, "pre_mix.2": [0.500001] * 4}}]})
        tensors = {}
        for layer in range(3):
            # Zero router and bias tie both experts. Ascending IDs break the tie
            # and each expert receives half of the fixture's 1.5 route scale.
            tensors[f"ffn_moe_topk-{layer}"] = {"dtype": "int32", "shape": [1, 2], "values": [0, 1]}
            tensors[f"ffn_moe_weights_scaled-{layer}"] = {
                "dtype": "float32", "shape": [1, 2], "values": [0.75, 0.75]}
            tensors[f"ffn_shexp-{layer}"] = {"dtype": "float32", "shape": [1, 32], "values": [0] * 32}
        newest = input_tokens[epoch]
        previous = input_tokens[epoch - 1] if epoch else 0
        row_id = ((3 * newest) ^ (5 * previous)) % 7
        tensors["engram_ids-0"] = {"dtype": "int32", "shape": [1, 1], "values": [row_id]}
        tensors["engram_rows-0"] = {"dtype": "float32", "shape": [1, 1, 32], "values": [0] * 32}
        tensors["engram_out-0"] = {"dtype": "float32", "shape": [1, 4, 32], "values": hidden * 4}
        save(layer_reference / f"epoch-{epoch}.json", {
            "schema": "ndnsf-di-gguf-layer-oracle-v1", "modelDigest": model,
            "sourceRevision": revision, "epoch": epoch, "tensors": tensors})
    save(reference / "complete.json", dict(workload, generatedTokens=oracle["tokenIds"]))
    return policy, reference


def verify_oracle_rejections(compare, policy, reference, captures, final, request, env, work):
    early = work / "oracle-early-eos"
    early.mkdir()
    complete = json.loads((reference / "complete.json").read_bytes())
    save(early / "complete.json", dict(complete, generatedTokens=[complete["eosToken"]]))
    stopped = json.loads(final.read_bytes())
    early_final = work / "oracle-early-eos-final.json"
    save(early_final, dict(stopped, tokenIds=[complete["eosToken"]], finishReason="eos"))
    result = subprocess.run([compare, policy, early, captures["Stage0"], captures["Stage1"],
                             early_final, request], env=env, capture_output=True, timeout=30)
    if (result.returncode != 1 or
            b"reference did not cover the required decode epochs" not in result.stderr):
        raise RuntimeError("EOS before the required decode epochs did not fail the coverage check")

    terminal = work / "oracle-negative-terminal"
    shutil.copytree(captures["Stage1"], terminal)
    for path in terminal.glob("*.json"):
        original = json.loads(path.read_bytes())
        record = original["record"]
        if record["requestId"] == request and record["inferenceEpoch"] == 1:
            break
    else:
        raise RuntimeError("comparison rejection fixture lacks the expected decode epoch")

    def reject():
        result = subprocess.run([compare, policy, reference, captures["Stage0"], terminal,
                                 final, request], env=env, capture_output=True, timeout=30)
        if result.returncode != 1:
            raise RuntimeError("oracle accepted altered candidate evidence")
        return result

    path.unlink()
    if b"missing committed epoch" not in reject().stderr:
        raise RuntimeError("missing epoch did not reach the comparison coverage check")
    saved_name = record["gguf"]["receivedDataName"]
    record["gguf"]["receivedDataName"] = saved_name + "/foreign"
    save(path, original)
    if b"different published and admitted Data names" not in reject().stderr:
        raise RuntimeError("altered Data name did not reach the cross-role binding check")
    record["gguf"]["receivedDataName"] = saved_name
    logits = record["logits"][0]["values"]
    saved_logit = logits[0]
    logits[0] += 1
    save(path, original)
    result = json.loads(reject().stdout)
    if result["matched"] or result["matchedEpochs"] != 1 or "outside tolerance" not in result["reason"]:
        raise RuntimeError("altered logit did not fail comparison at the changed decode epoch")
    logits[0] = saved_logit
    layer_tensors = record["gguf"]["layerTensors"]
    shared = layer_tensors.pop("ffn_shexp-2")
    save(path, original)
    result = json.loads(reject().stdout)
    if result["matchedEpochs"] != 1 or "missing layer tensor: ffn_shexp-2" not in result["reason"]:
        raise RuntimeError("missing shared expert tensor did not fail layer coverage")
    layer_tensors["ffn_shexp-2"] = shared
    layer_tensors["ffn_moe_topk-2"]["values"].reverse()
    save(path, original)
    result = json.loads(reject().stdout)
    if result["matchedEpochs"] != 1 or "layer integer differs: ffn_moe_topk-2" not in result["reason"]:
        raise RuntimeError("a different expert route did not fail the exact layer comparison")


def verify_handoffs(output, label, epochs, prefill_chunks=1):
    request_log = (output / f"{label}.log").read_text()
    selected = re.findall(r"NDNSF_DI_NATIVE_SELECTION_COMMITTED requestId=(\S+)", request_log)
    if len(selected) != 1:
        raise RuntimeError(f"{label} did not commit one Selection")
    request, = selected
    cpu = re.findall(r"component=di-cli executionRole=requester phase=terminal [^\n]* "
                     r"requestId=" + re.escape(request) + r" [^\n]* process_cpu_us=(\d+)", request_log)
    if len(cpu) != 1:
        raise RuntimeError(f"{label} lacks unique requester CPU timing")
    owners = {role: actor for actor, role in ROLES.items()}
    routes = {("Stage0", "Stage1"): "PIPELINE", ("Stage1", "Stage0"): "TOKEN_FEEDBACK"}
    seen = {}
    marker = "NDNSF_DI_DEPENDENCY_OBJECT "
    for actor in ROLES:
        provider_log = (output / f"{actor}.log").read_text().splitlines()
        if not any(f"NDNSF_DI_GRANT_VERIFIED requestId={request} " in line for line in provider_log):
            raise RuntimeError(f"{actor} did not verify the grant in {label}")
        if not any("sessionsDrained=true residentsDrained=true" in line for line in provider_log):
            raise RuntimeError(f"{actor} reported no drain receipt")
        for line in provider_log:
            if marker not in line or f" session={request} " not in line:
                continue
            fields = dict(field.split("=", 1) for field in line.split(marker, 1)[1].split())
            direction = fields["direction"]
            if fields["status"] != "ok" or direction not in ("publish-exact-ndn", "fetch-exact-ndn"):
                raise RuntimeError(f"unqualified transport record in {label}")
            producer, consumer = fields["producer"], fields["consumer"]
            name = fields["planned_name"]
            ordinal = re.search(r"/8=round/8=(\d+)/", name)
            batch = re.search(r"/8=batch/8=(\d+)/", name)
            if (not ordinal or not batch or
                    f"/8=op/8={routes.get((producer, consumer))}/" not in name or
                    not name.startswith(f"/8=example/8=hello/8={owners[producer]}/") or
                    actor != owners[producer if direction == "publish-exact-ndn" else consumer]):
                raise RuntimeError(f"transport identity mismatch in {label}")
            key = (producer, consumer, int(ordinal[1]), int(batch[1]), direction)
            payload_bytes = int(fields["encoded_payload_bytes"])
            if key in seen or payload_bytes <= 0:
                raise RuntimeError(f"duplicate or empty dependency in {label}")
            seen[key] = (name, payload_bytes)
    activation_names = []
    for route in routes:
        for epoch in range(epochs):
            count = prefill_chunks if routes[route] == "PIPELINE" and epoch == 0 else 1
            for batch in range(count):
                published = seen.pop((*route, epoch, batch, "publish-exact-ndn"), None)
                fetched = seen.pop((*route, epoch, batch, "fetch-exact-ndn"), None)
                if published is None or published != fetched:
                    raise RuntimeError(
                        f"protected object mismatch in {label}: {route} epoch {epoch} batch {batch}")
                if routes[route] == "PIPELINE":
                    activation_names.append(published[0])
    # The ordinary stop drain may publish one final activation marker after the sampler exits.
    if seen.keys() - {("Stage0", "Stage1", epochs, 0, "publish-exact-ndn")}:
        raise RuntimeError(f"unexpected object after terminal feedback in {label}")
    return {"requestId": request, "requesterCpuMsThroughTerminal": int(cpu[0]) / 1000,
            "protectedActivationObjects": len(activation_names), "protectedFeedbackObjects": epochs,
            "activationDataNames": activation_names}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--extra-library-path", type=Path)
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--check-cancellation", action="store_true",
                        help="cancel a live request before running the ordinary requests")
    args = parser.parse_args()
    if args.prepare_only and args.check_cancellation:
        parser.error("--check-cancellation requires running the network fixture")
    if not args.prepare_only and os.geteuid() != 0:
        parser.error("MiniNDN requires root")
    os.umask(0o077)
    prefix = args.prefix.resolve(strict=True)
    output = args.output.absolute()
    output.mkdir(parents=True, exist_ok=False)
    paths = {"fixture": "libexec/ndnsf-tests/gguf-stage-fixture",
             "index": "bin/ndnsf-di-gguf-index", "provider": "bin/di-native-provider",
             "compare": "bin/ndnsf-di-gguf-compare",
             "authority": "bin/DI_NativeArtifactAuthority", "requester": "bin/DI_NativeRequester",
             "controller": "bin/App_ServiceController"}
    commands = {name: prefix / relative for name, relative in paths.items()}
    libraries = [prefix / "lib"]
    if args.extra_library_path:
        libraries.append(args.extra_library_path.resolve(strict=True))
    env = dict(os.environ, LD_LIBRARY_PATH=":".join(map(str, libraries)),
               NDN_LOG="ndn_service_framework.*=INFO:ndnsf.di.*=DEBUG",
               NDNSF_DI_RUNTIME_TIMING="1", NDNSF_PHASE_TIMING="1",
               NDNSF_TEST_FIXTURE_ROOT=str(prefix / "share/ndnsf/tests/fixtures"))
    receipt = {"status": "UNQUALIFIED", "boundary": "installed-artifacts"}
    try:
        receipt["artifactDigests"] = {name: sha(path.read_bytes()) for name, path in
                                      commands.items()}
        receipt["launcherDigest"] = sha(Path(__file__).read_bytes())
        receipt["diLibraryDigest"] = sha((prefix / "lib/libndnsf-distributed-inference.so").read_bytes())
        receipt["topologyDigest"] = sha(TOPOLOGY.read_bytes())
        receipt["boundary"] = "local-materials"
        fixture = runpy.run_path(str(ROOT / "tests/standalone/run-spec182-native-grant-process.py"))
        with tempfile.TemporaryDirectory(prefix="gguf-spec273-") as directory:
            work = Path(directory)
            model, catalog, metadata = prepare_model(work, commands, env)
            receipt["materialDigest"] = metadata["ggufMaterialIndexDigest"]
            receipt["modelManifestDigest"] = metadata["ggufModelManifestDigest"]
            receipt["inputDigest"] = sha((model / "input.bundle").read_bytes())
            receipt["oracleDigest"] = sha((model / "oracle.json").read_bytes())
            receipt["boundary"] = "actor-configuration"
            staging = work / "staged-shards"
            environments, invocations, config = prepare_actors(work, catalog, metadata,
                                                               commands, env, fixture, staging)
            receipt["configurationDigest"] = sha(config.read_bytes())
            receipt["tokenizerDigest"] = json.loads(config.read_bytes())["request"]["tokenizer_digest"]
            receipt["boundary"] = "stage-materials"
            receipt["stagingPlan"] = stage_model(staging, model, catalog, config, commands, env)
            receipt["boundary"] = "requester-prepare-only"
            with (output / "prepare.log").open("wb") as log:
                subprocess.run([commands["requester"], "--config", config, "--prepare-only"],
                               check=True, timeout=30, env=environments["user"],
                               stdout=log, stderr=subprocess.STDOUT)
            if not args.prepare_only:
                fixture["install_termination_handlers"]()
                run_network(parser, output, work, commands, environments, invocations, config,
                            model, fixture, receipt, check_cancellation=args.check_cancellation)
            receipt["boundary"] = None
            receipt["status"] = "PREPARED" if args.prepare_only else "PASS"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        receipt["error"] = str(error)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            receipt["failureDetail"] = error.stderr.decode("utf-8", errors="replace")[-2048:]
        print(f"Spec 273 {receipt['boundary']}: {error}", file=sys.stderr)
        return 1
    finally:
        save(output / "result.json", receipt)


if __name__ == "__main__":
    sys.exit(main())
