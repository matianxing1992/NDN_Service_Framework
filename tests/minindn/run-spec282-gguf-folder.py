#!/usr/bin/env python3
"""Run installed GGUF folder Providers over the Spec 273 MiniNDN topology."""

import argparse
import json
import os
import re
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SPEC273 = ROOT / "tests/minindn/run-spec273-gguf.py"
SPEC273_MODULE = runpy.run_path(str(SPEC273))

BASE = SPEC273_MODULE["BASE"]
SERVICE = SPEC273_MODULE["SERVICE"]
TOPOLOGY = SPEC273_MODULE["TOPOLOGY"]
save = SPEC273_MODULE["save"]
sha = SPEC273_MODULE["sha"]
digest = SPEC273_MODULE["digest"]
prepare_actor_credentials = SPEC273_MODULE["prepare_actor_credentials"]
run_minindn_sessions = SPEC273_MODULE["run_minindn_sessions"]

MODEL_NAME = "/Model/Qwen4-35B-A3B"
MODEL_FAMILY = "gguf-llama-folder"
ADAPTER_ID = "gguf-llama-folder"
BACKENDS = {"cuda": "gguf-llama-folder-cuda", "cpu": "gguf-llama-folder-cpu"}
WHOLE_ABI = "ndnsf-di-gguf-llama-folder-v1"
RANGE_ABI = "ndnsf-di-gguf-llama-qwen4-range-v1"
EOS_TOKEN_ID = 248046
CONTEXT_TOKENS = 2048
MAX_FIXTURE_PAYLOAD_BYTES = 64 * 1024
QWEN4_PP_ELEMENTS_PER_TOKEN = 4 * 2048 + 2
EXPECTED_ARCHITECTURE = "qwen4exp"
PROTECTION_EPOCH = "epoch-1"
GROUP = BASE + "/group"
CONTROL_ACTORS = {"controller": "requester", "authority": "requester",
                  "user": "requester"}
PATHS = {"controller": "bin/App_ServiceController",
         "authority": "bin/DI_NativeArtifactAuthority",
         "provider": "bin/di-native-provider",
         "requester": "bin/DI_NativeRequester",
         "runner": "bin/ndnsf-di-gguf-runner",
         "library": "lib/libndnsf-distributed-inference.so"}


def integer_array(value, field):
    if not isinstance(value, list) or not value:
        raise ValueError(f"reference {field} must be a non-empty array")
    result = []
    for item in value:
        if isinstance(item, bool) or not isinstance(item, int) or item < 0:
            raise ValueError(f"reference {field} must contain non-negative integers")
        result.append(item)
    return result


def first_array(document, keys):
    for key in keys:
        if key in document:
            return integer_array(document[key], key)
    return None


def load_reference(path, source_digest, tokenizer_digest, eos_token_id, context_tokens):
    document = json.loads(path.read_bytes())
    if not isinstance(document, dict):
        raise ValueError("reference JSON must be an object")
    prompt = first_array(document, ("promptTokenIds", "promptTokens"))
    generated = first_array(document, ("tokenIds", "generatedTokens", "tokens"))
    if prompt is None:
        raise ValueError("reference JSON must declare promptTokenIds or promptTokens "
                         "(standalone runner promptTokens may be only a count)")
    if generated is None:
        raise ValueError("reference JSON must declare tokenIds, generatedTokens or tokens")
    for field in ("modelDigest", "model_manifest_digest"):
        if field in document and document[field] != source_digest:
            raise ValueError(f"reference {field} differs from the prepared cache identity")
    for field in ("tokenizerDigest", "tokenizer_digest"):
        if field in document and document[field] != tokenizer_digest:
            raise ValueError(f"reference {field} differs from the official tokenizer")
    for field in ("eosToken", "eosTokenId", "eos_token_id"):
        if field in document and document[field] != eos_token_id:
            raise ValueError(f"reference {field} differs from tokenizer EOS {eos_token_id}")
    if "maxNewTokens" in document and document["maxNewTokens"] != len(generated):
        raise ValueError("reference maxNewTokens differs from the generated token count")
    if len(prompt) + len(generated) > context_tokens:
        raise ValueError("reference workload exceeds the recipe context_tokens budget")
    # The installed C++ tokenizer emits the actual inference input. The
    # independent reference runner supplies the expected generated token IDs.
    bundle = bytes.fromhex(document.get("inputBundleHex", ""))
    if not bundle or len(bundle) > MAX_FIXTURE_PAYLOAD_BYTES:
        raise ValueError("reference inputBundleHex must contain the native tokenizer output")
    return {"promptTokenIds": prompt, "tokenIds": generated, "inputBundle": bundle,
            "sourceRevision": document.get("sourceRevision", "")}


def load_cache_entry(path, source_revision, architecture):
    if not path.is_absolute() or path.is_symlink() or not path.is_dir():
        raise ValueError("--gguf-cache-dir must be an absolute non-symlink directory")
    if path.resolve(strict=True) != path:
        raise ValueError("--gguf-cache-dir must be canonical without symlink escapes")
    identity = path / "cache-identity.json"
    if identity.is_symlink() or not identity.is_file():
        raise ValueError("--gguf-cache-dir lacks a regular cache-identity.json")
    encoded = identity.read_bytes()
    if not encoded or len(encoded) > 65536:
        raise ValueError("cache-identity.json is empty or exceeds 64 KiB")
    manifest = json.loads(encoded)
    if not isinstance(manifest, dict) or set(manifest) != {"schema", "architecture", "shards", "tokenizerDigest"}:
        raise ValueError("cache-identity.json must contain schema, architecture, tokenizerDigest and shards")
    if manifest["schema"] != "ndnsf-di-gguf-folder-v1":
        raise ValueError("cache-identity.json schema is not ndnsf-di-gguf-folder-v1")
    if manifest["architecture"] != architecture:
        raise ValueError("cache-identity.json architecture is not " + architecture)
    shards = manifest["shards"]
    if not isinstance(shards, list) or not shards:
        raise ValueError("cache-identity.json shards must be a non-empty array")
    source_bytes = 0
    for shard in shards:
        if not isinstance(shard, dict) or set(shard) != {"file", "bytes", "digest"}:
            raise ValueError("cache-identity.json shard entries must contain file, bytes, digest")
        name, size, shard_digest = shard["file"], shard["bytes"], shard["digest"]
        if (not isinstance(name, str) or not name.endswith(".gguf") or "/" in name or
                name.startswith(".") or isinstance(size, bool) or not isinstance(size, int) or
                size <= 0 or not isinstance(shard_digest, str) or
                not shard_digest.startswith("sha256:") or len(shard_digest) != 71):
            raise ValueError("cache-identity.json contains an invalid shard entry")
        shard_path = path / name
        if shard_path.is_symlink() or not shard_path.is_file():
            raise ValueError("prepared cache shard is missing: " + name)
        if shard_path.stat().st_size != size:
            raise ValueError("prepared cache shard size differs from cache-identity.json: " + name)
        source_bytes += size
    source_digest = digest(manifest)
    return {"manifest": manifest, "directory": path, "sourceDigest": source_digest,
            "sourceBytes": source_bytes, "sourceRevision": source_revision}


def load_tokenizer(path, eos_token_id):
    encoded = path.read_bytes()
    document = json.loads(encoded)
    added = document.get("added_tokens", []) if isinstance(document, dict) else []
    if not isinstance(added, list) or not any(
            isinstance(item, dict) and item.get("id") == eos_token_id for item in added):
        raise ValueError(f"official tokenizer does not declare EOS token ID {eos_token_id}")
    return sha(encoded)


def prepare_profile(work, env, fixture, cache, tokenizer, reference, backend, options):
    roles_by_actor = (SPEC273_MODULE["ROLES"] if options.cut else {"provider": "Whole"})
    roles = list(roles_by_actor.values())
    actors = dict(CONTROL_ACTORS, **{actor: SPEC273_MODULE["ACTORS"][actor]
                                     for actor in roles_by_actor})
    backend_abi = RANGE_ABI if options.cut else WHOLE_ABI
    planner_kind = "gguf-folder-pp" if options.cut else "gguf-folder-whole"
    credentials = prepare_actor_credentials(work, env, fixture, base=BASE, actors=actors)
    environments = credentials["environments"]
    identities = credentials["identities"]
    authority_private = credentials["authorityPrivate"]
    authority_public = credentials["authorityPublic"]
    requester_private = credentials["requesterPrivate"]
    requester_public = credentials["requesterPublic"]
    content = credentials["contentKey"]
    source_digest = cache["sourceDigest"]
    tokenizer_digest = reference["tokenizerDigest"]
    graph = digest({"schema": "ndnsf-di-gguf-folder-graph-v1", "manifest": source_digest})
    semantics = digest({"schema": "ndnsf-di-gguf-folder-semantics-v1",
                        "architecture": cache["manifest"]["architecture"]})
    schema = digest("ndnsf-di-gguf-folder-pipeline-v1")
    profile_digest = digest({"schema": "ndnsf-di-gguf-folder-artifact-profile-v1",
                             "backend_abi": backend_abi, "quantization": options.quantization,
                             "context_tokens": options.context_tokens})
    adapter = SPEC273_MODULE["adapter_descriptor"](
        ADAPTER_ID, "1", schema, backend_abi, ["gguf"], ["task"], [backend],
        ["float32"], schema, schema, schema, schema, schema, schema, True, False)
    model = SPEC273_MODULE["model_descriptor"](
        options.model_name, source_digest, semantics, graph, "gguf", "float32", adapter,
        cache["sourceRevision"])
    budget = options.device_budget_mib << 20
    resource = {"backends": [backend], "weight_bytes": budget, "workspace_bytes": 0,
                "kv_bytes": 0, "activation_bytes": 0, "transient_bytes": 0,
                "safety_margin": 1.0}
    max_source_bytes = cache["sourceBytes"]
    catalog = {
        "schema": "ndnsf-di-native-request-catalog-v1", "model": model,
        "source": {"data_name": BASE + "/user/model/" + source_digest[7:],
                   "digest": source_digest, "model_manifest_digest": source_digest,
                   "canonical_graph_digest": graph,
                   "gguf_folder": str(cache["directory"])},
        "splitter": {"kind": "GGUF_FOLDER", "roles": roles,
                     "resources_by_role": {role: resource for role in roles}},
        "recipe": {"artifact_profile_digest": profile_digest, "backend_abi": backend_abi,
                   "quantization": options.quantization, "protection_epoch": PROTECTION_EPOCH,
                   "context_tokens": options.context_tokens},
        "input_format": "OPAQUE", "max_payload_bytes": MAX_FIXTURE_PAYLOAD_BYTES}
    if options.cut:
        catalog["splitter"]["cuts"] = [options.cut]
    metadata = {
        "ggufBackendAbi": backend_abi,
        "ggufModelManifestDigest": source_digest,
        "ggufMaterialIndexDigest": source_digest,
        "ggufShardDirectory": str(cache["directory"]),
        "gguf_runner": str(options.gguf_runner),
        "gguf_context_tokens": str(options.context_tokens),
        "gguf_threads": str(options.threads),
        "gguf_gpu_layers": str(options.gpu_layers),
        "gguf_cpu_moe": "true" if backend.endswith("-cuda") else "false",
        "gguf_moe_cache_mib": str(options.moe_cache_mib),
        "gguf_timeout_ms": str(options.runner_timeout_ms)}
    if options.moe_cache_cpu_share_pct:
        metadata["gguf_moe_cache_cpu_share_pct"] = str(options.moe_cache_cpu_share_pct)
    planner = {"schemaVersion": 2, "modelFamily": MODEL_FAMILY, "modelFormat": "gguf",
               "plannerKind": planner_kind, "runtimeBackend": backend,
               "executionPolicy": "DATA_DRIVEN_V2"}
    plan = work / "service-plan.json"
    save(plan, {"version": 2, "services": [{
        "service": SERVICE, "model": options.model_name, **planner, "planner": planner,
        "roles": roles, "dependencies": []}]})
    from cryptography.hazmat.primitives.serialization import (
        Encoding, PublicFormat, load_pem_public_key)

    policy = work / "controller/policy.conf"

    def policy_entry(kind, identity, services):
        return f"{kind}-policy\n{{\n  for {identity}\n  allow\n  {{\n" + (
            "".join(f"    {service}\n" for service in services)) + "  }\n}\n"

    provider_policy = [policy_entry("provider", BASE + "/authority", ["/HELLO"])]
    offer_entries, public_files, recipients = [], {}, {}
    commands = {}
    manifests = []
    provider_names = []
    for actor, role in roles_by_actor.items():
        provider = BASE + "/" + actor
        directory = work / actor
        provider_names.append(provider)
        provider_policy.append(policy_entry(
            "provider", provider, [SERVICE, f"{SERVICE}/ROLE/{role}"]))
        recipient_private = directory / "recipient-private.pem"
        recipient_public = directory / "recipient-public.pem"
        offer_private = directory / "offer-private.pem"
        offer_public = directory / "offer-public.pem"
        for private, public in ((recipient_private, recipient_public),
                                (offer_private, offer_public)):
            SPEC273_MODULE["invoke"](
                ["openssl", "genpkey", "-algorithm", "ED25519", "-out", private], env)
            public.write_bytes(SPEC273_MODULE["invoke"](
                ["openssl", "pkey", "-in", private, "-pubout"], env))
        recipients[provider] = str(recipient_public)
        signer_key = sha(load_pem_public_key(offer_public.read_bytes()).public_bytes(
            Encoding.Raw, PublicFormat.Raw))
        public_files[signer_key] = str(offer_public)
        cert = fixture["certificate_name"](environments[actor], provider)
        offer_entries.append({"provider": provider, "service": SERVICE,
                              "keyLocatorPrefix": fixture["certificate_key_name"](cert),
                              "signerKeyId": signer_key, "certificateName": cert})
        authority_hint = directory / "authority-public.pem"
        shutil.copyfile(authority_public, authority_hint)
        save(directory / "trust-root-registry-v1.json", {
            "schemaVersion": 1, "status": "CONFIGURED", "artifactPolicyAuthority": {
                "acceptedModelFamilies": [options.model_name.rsplit("/", 1)[-1]],
                "authorityId": BASE + "/authority", "grantSchema": "ndnsf-di-key-grant-v1",
                "keyId": "qwen4-gguf-key", "protectionEpochs": [PROTECTION_EPOCH],
                "publicKeyAlgorithm": "ed25519",
                "publicKeyPath": str(authority_hint.relative_to(work)),
                "publicKeySha256": sha(authority_hint.read_bytes()),
                "signatureAlgorithm": "ed25519"}})
        recipient_map = directory / "recipient-key-map.json"
        save(recipient_map, {provider: str(recipient_private)})
        environments[actor].update(
            SPEC181_GRANT_AUTHORITY_PUBLIC_KEY=str(authority_hint),
            SPEC181_PROVIDER_RECIPIENT_KEY_MAP=str(recipient_map))
        manifest = directory / "service-manifest.json"
        save(manifest, {"services": [{
            "name": SERVICE, "model": options.model_name, "roles": [role],
            "artifacts": [{"artifact": "/Artifact/GgufFolder/" + role, "kind": "gguf",
                           "role": role, "backend": backend, "metadata": metadata}]}]})
        manifests.append(manifest)
        command = [
            options.prefix / PATHS["provider"], "--plan", plan, "--manifest", manifest,
            "--service", SERVICE, "--provider", provider, "--group", GROUP,
            "--controller", BASE + "/controller", "--trust-schema",
            directory / "trust-schema.conf", "--roles", role, "--serve",
            "--run-for-ms", str(options.run_for_ms), "--artifact-cache-dir",
            directory / "cache", "--selection-offer-key-file", offer_private,
            "--offer-backend", backend, "--offer-can-provision", "--offer-has-model",
            "--tokenizer-json", options.tokenizer, "--statistics-file", directory / "stats.jsonl"]
        if backend.endswith("-cuda"):
            command += ["--offer-device", "cuda:" + str(options.cuda_device)]
        commands[actor] = command
    policy.write_text(
        f"name {BASE}/controller/NDNSF/ControllerPolicy/v1\n"
        "provider-policies\n{\n" + "".join(provider_policy) + "}\n"
        "user-policies\n{\n" + policy_entry("user", BASE + "/user",
                                             [SERVICE, "/HELLO"]) + "}\n")
    authority_config = work / "authority/authority.json"
    save(authority_config, {
        "schema": "ndnsf-di-native-authority-v1", "run_for_ms": options.run_for_ms,
        "permission_bootstrap_ms": max(30000, options.bootstrap_ms),
        "max_grant_ttl_ms": max(90000, options.timeout_ms),
        "authority": {"identity": BASE + "/authority", "service": "/HELLO", "group": GROUP,
                      "controller_identity": BASE + "/controller",
                      "requester_identity": BASE + "/user",
                      "protection_epoch": PROTECTION_EPOCH,
                      "content_key_id": "qwen4-gguf-key",
                      "trust_schema_file": "trust-schema.conf",
                      "authority_private_key_file": str(authority_private),
                      "requester_public_key_file": str(requester_public),
                      "content_key_file": str(content),
                      "allowed_model_manifests": [source_digest],
                      "recipient_public_key_files": recipients,
                      "publication_sources": {source_digest: {
                          "model_name": options.model_name, "model_content_digest": source_digest,
                          "canonical_source_digest": source_digest,
                          "artifact_profile_digest": profile_digest}}}})
    commands.update(
        controller=[options.prefix / PATHS["controller"], "--controller-prefix",
                    BASE + "/controller", "--policy-file", policy, "--trust-schema",
                    work / "controller/trust-schema.conf", "--ensure-identities",
                    ",".join(identities[1:]), "--no-serve-certificates",
                    "--run-for-ms", str(options.run_for_ms)],
        authority=[options.prefix / PATHS["authority"], "--config", authority_config])
    options_document = work / "user/options.json"
    save(options_document, {"useCache": True, "outputMode": "TOKEN_STREAMING",
                            "maxNewTokens": len(reference["tokenIds"]),
                            "eosTokenIds": [options.eos_token_id],
                            "tokenizerDigest": tokenizer_digest})
    input_bundle = work / "user/input.bundle"
    input_bundle.write_bytes(reference["inputBundle"])
    candidate = digest(catalog)
    catalog_path = work / "catalog.json"
    save(catalog_path, catalog)
    requester = work / "user/requester.json"
    save(requester, {
        "schema": "ndnsf-di-native-requester-v1", "catalog": catalog,
        "statistics_file": str(work / "user/request-statistics.jsonl"),
        "core": {"requester_identity": BASE + "/user",
                 "authority_identity": BASE + "/controller", "group": GROUP,
                 "trust_schema_file": "trust-schema.conf"},
        "grant": {"authority_identity": BASE + "/authority",
                  "authority_service": "/HELLO",
                  "authority_public_key_file": str(authority_public),
                  "requester_private_key_file": str(requester_private),
                  "protection_epoch": PROTECTION_EPOCH},
        "offer_admission": {
            "policy": {"schema": "spec180-provider-offer-trust-v1",
                       "candidateId": "spec282", "candidateDigest": candidate,
                       "trustSchema": BASE + "/trust", "entries": offer_entries},
            "public_key_files": public_files, "candidate_digest": candidate},
        "limits": {"bootstrap_ms": options.bootstrap_ms,
                   "max_source_bytes": max_source_bytes,
                   "max_assembled_bytes": 1 << 20},
        "request": {"service": SERVICE, "task": "task",
                    "generation_mode": "TOKEN_STREAMING",
                    "tokenizer_digest": tokenizer_digest,
                    "options_file": str(options_document),
                    "adapter_composition_digest": digest(adapter),
                    "task_descriptor_digest": digest("task"),
                    "input_layout_digest": digest("input-layout"),
                    "security_policy_digest": sha(policy.read_bytes()),
                    "max_candidates": len(roles), "max_policy_ms": 5000,
                    "provider_names": provider_names, "timeout_ms": options.timeout_ms,
                    "ack_timeout_ms": options.ack_timeout_ms,
                    "no_progress_ms": options.no_progress_ms,
                    "interest_lifetime_ms": 5000, "max_event_retries": 8,
                    "independent_requests": False},
        "stream_oracle": {"token_ids": reference["tokenIds"]}})
    return {"environments": environments, "commands": commands, "requester": requester,
            "input": input_bundle, "plan": plan, "manifests": manifests,
            "actors": actors, "roles": roles_by_actor, "backendAbi": backend_abi,
            "authority": authority_config, "catalog": catalog_path,
            "metadata": metadata, "sourceDigest": source_digest,
            "sourceBytes": cache["sourceBytes"], "maxSourceBytes": max_source_bytes,
            "profileDigest": profile_digest, "tokenizerDigest": tokenizer_digest,
            "graphDigest": graph, "candidateDigest": candidate,
            "inputDigest": sha(input_bundle.read_bytes())}


def load_provider_statistics(path, expected_requests, backend, prompt_count, tokens, role):
    if not path.is_file():
        raise RuntimeError("Provider did not write its statistics file")
    rows = [json.loads(line) for line in path.read_text().splitlines() if line.strip()]
    requests = {row["requestId"]: row for row in rows if row.get("type") == "request"}
    if set(requests) != set(expected_requests):
        raise RuntimeError("Provider statistics do not cover exactly the admitted requests")
    dashboard = []
    runner = BACKENDS[backend]
    # Stage1 receives four residual streams, a position and a token ID per position.
    input_scale = QWEN4_PP_ELEMENTS_PER_TOKEN if role == "Stage1" else 1
    epochs = events = 0
    for request_id in expected_requests:
        row = requests[request_id]
        if not row.get("completionAdmitted") or not row.get("hasEpochStatistics"):
            raise RuntimeError("Provider request did not commit its generation epochs")
        if row.get("epochsExecuted") != len(tokens):
            raise RuntimeError("Provider epoch count differs from the frozen token count")
        observations = row.get("cacheObservations") or []
        if len(observations) != len(tokens) or any(
                entry.get("inferenceEpoch") != index or
                entry.get("actualNewInputExtent") != input_scale * (1 if index else prompt_count) or
                entry.get("representedPrefixTokenCount") != prompt_count + index or
                entry.get("decodeStateHit") is not bool(index)
                for index, entry in enumerate(observations)):
            raise RuntimeError("Provider state lineage does not cover the frozen sequence")
        evidence = row.get("finalExecutionEvidence") or {}
        # Embedded evidence uses the canonical legacy wire booleans, as JSON strings.
        if (evidence.get("runnerKind") != runner or evidence.get("realCompute") not in (True, "true") or
                evidence.get("executionCompleted") not in (True, "true") or
                evidence.get("cpuFallbackUsed") not in (False, "false")):
            raise RuntimeError("Provider execution evidence does not match the selected backend")
        device = evidence.get("device", {})
        if backend == "cuda":
            if device.get("kind") != "cuda" or device.get("id") in (None, ""):
                raise RuntimeError("CUDA Provider did not record a CUDA device execution")
        elif device.get("kind") != "cpu":
            raise RuntimeError("CPU Provider did not record a CPU device execution")
        started, finished = row.get("startedSteadyNs"), row.get("finishedSteadyNs")
        duration = ((finished - started) / 1e9 if isinstance(started, int) and
                    isinstance(finished, int) and finished >= started > 0 else None)
        epochs += row.get("epochsExecuted", 0)
        events += row.get("eventsPublished", 0)
        dashboard.append({
            "requestId": request_id, "runnerKind": evidence.get("runnerKind"),
            "deviceKind": device.get("kind"), "deviceId": device.get("id"),
            "cpuModelExecution": backend == "cpu",
            "gpuModelExecution": backend == "cuda",
            "epochsExecuted": row.get("epochsExecuted"),
            "eventsPublished": row.get("eventsPublished"),
            "providerSeconds": duration,
            "providerCpuSeconds": ((row["finishedProcessCpuNs"] -
                                    row["startedProcessCpuNs"]) / 1e9
                                   if isinstance(row.get("finishedProcessCpuNs"), int) and
                                   isinstance(row.get("startedProcessCpuNs"), int) else None)})
    return {"requests": len(requests), "epochsExecuted": epochs,
            "eventsPublished": events, "dashboard": dashboard}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path,
                        help="installed NDNSF prefix")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--gguf-cache-dir", required=True, type=Path,
                        help="prepared cache entry containing cache-identity.json")
    parser.add_argument("--tokenizer", required=True, type=Path,
                        help="official tokenizer.json")
    parser.add_argument("--reference", required=True, type=Path,
                        help="frozen promptTokenIds/tokenIds or NDNSF runner JSON")
    parser.add_argument("--extra-library-path", type=Path, action="append", default=[],
                        help="additional library directory (repeatable)")
    parser.add_argument("--model-name", default=MODEL_NAME)
    parser.add_argument("--architecture", default=EXPECTED_ARCHITECTURE)
    parser.add_argument("--backend", choices=sorted(BACKENDS), default="cuda")
    parser.add_argument("--cuda-device", type=int, default=0)
    parser.add_argument("--gpu-layers", type=int)
    parser.add_argument("--threads", type=int, default=4)
    parser.add_argument("--context-tokens", type=int, default=CONTEXT_TOKENS)
    parser.add_argument("--moe-cache-mib", type=int, default=0)
    parser.add_argument("--moe-cache-cpu-share-pct", type=int, default=0)
    parser.add_argument("--device-budget-mib", type=int, default=9216)
    parser.add_argument("--eos-token-id", type=int, default=EOS_TOKEN_ID)
    parser.add_argument("--quantization", default="ud-iq4-xs")
    parser.add_argument("--source-revision", default="")
    parser.add_argument("--timeout-ms", type=int, default=600000)
    parser.add_argument("--ack-timeout-ms", type=int, default=10000)
    parser.add_argument("--no-progress-ms", type=int, default=120000)
    parser.add_argument("--run-for-ms", type=int, default=1800000)
    parser.add_argument("--bootstrap-ms", type=int, default=120000)
    parser.add_argument("--runner-timeout-ms", type=int, default=900000)
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--cleanup-timeout", type=int, default=60)
    parser.add_argument("--gguf-runner", type=Path, help="installed GGUF runner executable")
    parser.add_argument("--cut", type=int, help="two Provider decoder cut, in layer indices")
    parser.add_argument("--prepare-only", action="store_true")
    args = parser.parse_args()
    if args.cut is not None and (args.cut <= 0 or args.architecture != EXPECTED_ARCHITECTURE):
        parser.error("a layer cut needs Qwen4 and a positive index")
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    if args.context_tokens <= 0 or args.threads <= 0 or args.device_budget_mib <= 0:
        parser.error("context tokens, threads and device budget must be positive")
    if args.cuda_device < 0:
        parser.error("--cuda-device must not be negative")
    if args.moe_cache_mib < 0 or args.moe_cache_mib > 1024 * 1024:
        parser.error("--moe-cache-mib is outside the native bound")
    if not 0 <= args.moe_cache_cpu_share_pct <= 100:
        parser.error("--moe-cache-cpu-share-pct must be within 0..100")
    if args.moe_cache_cpu_share_pct and (args.backend != "cuda" or args.moe_cache_mib == 0):
        parser.error("CPU expert-cache share requires CUDA and a nonzero expert cache")
    if args.runner_timeout_ms <= 0 or args.runner_timeout_ms > 1800000:
        parser.error("--runner-timeout-ms is outside the native bound")
    if not args.prepare_only and os.geteuid() != 0:
        parser.error("MiniNDN requires root")
    os.umask(0o077)
    prefix = args.prefix.resolve(strict=True)
    output = args.output.absolute()
    output.mkdir(parents=True, exist_ok=False)
    receipt = {"status": "UNQUALIFIED", "boundary": "installed-artifacts"}
    try:
        cache_path = args.gguf_cache_dir.absolute()
        if cache_path != cache_path.resolve(strict=True):
            raise ValueError("--gguf-cache-dir must not traverse symlinks")
        tokenizer_path = args.tokenizer.resolve(strict=True)
        reference_path = args.reference.resolve(strict=True)
        args.tokenizer = tokenizer_path
        commands = {name: prefix / relative for name, relative in PATHS.items()}
        args.gguf_runner = (args.gguf_runner or commands["runner"]).absolute()
        if not os.access(args.gguf_runner, os.X_OK):
            raise ValueError("the configured GGUF runner is not executable")
        commands["runner"] = args.gguf_runner
        receipt["artifactDigests"] = {name: sha(path.read_bytes())
                                      for name, path in commands.items()}
        receipt["launcherDigest"] = sha(Path(__file__).read_bytes())
        receipt["topologyDigest"] = sha(TOPOLOGY.read_bytes())
        receipt["cacheIdentityFileDigest"] = sha(
            (cache_path / "cache-identity.json").read_bytes())
        receipt["referenceDigest"] = sha(reference_path.read_bytes())
        receipt["tokenizerFileDigest"] = sha(tokenizer_path.read_bytes())
        receipt["boundary"] = "local-inputs"
        cache = load_cache_entry(cache_path, args.source_revision, args.architecture)
        tokenizer_digest = load_tokenizer(tokenizer_path, args.eos_token_id)
        if tokenizer_digest != cache["manifest"]["tokenizerDigest"]:
            raise ValueError("tokenizer differs from the prepared cache identity")
        reference = load_reference(reference_path, cache["sourceDigest"], tokenizer_digest,
                                   args.eos_token_id, args.context_tokens)
        reference["tokenizerDigest"] = tokenizer_digest
        args.source_revision = args.source_revision or reference.get("sourceRevision", "")
        cache["sourceRevision"] = args.source_revision
        args.gpu_layers = (args.gpu_layers if args.gpu_layers is not None
                           else 42 if args.backend == "cuda" else 0)
        if args.gpu_layers < 0:
            raise ValueError("--gpu-layers must not be negative")
        if args.backend == "cpu" and (args.gpu_layers != 0 or args.moe_cache_mib != 0):
            raise ValueError("CPU backend requires --gpu-layers 0 and --moe-cache-mib 0")
        if args.backend == "cuda" and args.gpu_layers == 0:
            raise ValueError("CUDA backend requires positive --gpu-layers")
        libraries = [prefix / "lib", *[path.resolve(strict=True)
                                      for path in args.extra_library_path]]
        env = dict(os.environ, LD_LIBRARY_PATH=":".join(map(str, libraries)),
                   NDN_LOG=os.environ.get(
                       "NDN_LOG", "ndn_service_framework.*=INFO:ndnsf.di.*=DEBUG"),
                   NDNSF_DI_RUNTIME_TIMING="1", NDNSF_PHASE_TIMING="1")
        args.prefix = prefix
        fixture = runpy.run_path(
            str(ROOT / "tests/standalone/run-spec182-native-grant-process.py"))
        with tempfile.TemporaryDirectory(prefix="gguf-spec282-") as directory:
            work = Path(directory)
            profile = prepare_profile(work, env, fixture, cache, tokenizer_path,
                                      reference, BACKENDS[args.backend], args)
            receipt.update({
                "cacheIdentityDigest": profile["sourceDigest"],
                "sourceBytes": profile["sourceBytes"],
                "maxSourceBytes": profile["maxSourceBytes"],
                "modelName": args.model_name, "roles": profile["roles"], "cutLayer": args.cut,
                "backend": BACKENDS[args.backend], "backendAbi": profile["backendAbi"],
                "contextTokens": args.context_tokens, "threads": args.threads,
                "gpuLayers": args.gpu_layers,
                "cpuMoe": BACKENDS[args.backend].endswith("-cuda"),
                "moeCacheMib": args.moe_cache_mib,
                "moeCacheCpuSharePct": args.moe_cache_cpu_share_pct,
                "graphDigest": profile["graphDigest"],
                "artifactProfileDigest": profile["profileDigest"],
                "tokenizerDigest": profile["tokenizerDigest"],
                "promptTokenIds": reference["promptTokenIds"],
                "referenceTokenIds": reference["tokenIds"],
                "configurationDigest": sha(profile["requester"].read_bytes()),
                "inputDigest": profile["inputDigest"],
                "placement": {"backend": BACKENDS[args.backend],
                              "device": ("cuda:" + str(args.cuda_device)
                                         if args.backend == "cuda" else "cpu"),
                              "cpuModelExecution": args.backend == "cpu",
                              "gpuModelExecution": args.backend == "cuda"}})
            for path in (profile["requester"], profile["plan"], profile["authority"],
                         profile["catalog"]):
                (output / ("config-" + path.name)).write_bytes(path.read_bytes())
            for path in profile["manifests"]:
                (output / ("config-" + path.parent.name + "-" + path.name)).write_bytes(
                    path.read_bytes())
            receipt["boundary"] = "requester-prepare-only"
            with (output / "prepare.log").open("wb") as log:
                subprocess.run([prefix / PATHS["requester"], "--config",
                                profile["requester"], "--prepare-only"],
                               check=True, timeout=args.runner_timeout_ms / 1000,
                               env=profile["environments"]["user"],
                               stdout=log, stderr=subprocess.STDOUT)
            if not args.prepare_only:
                startup = [
                    ("controller", "ServiceController started",
                     profile["commands"]["controller"], 60),
                    ("authority", "NATIVE_GRANT_AUTHORITY_READY",
                     profile["commands"]["authority"], 60)]
                startup.extend(
                    (actor, "NDNSF_DI_NATIVE_PROVIDER_READY", profile["commands"][actor],
                     max(120, args.runner_timeout_ms / 1000)) for actor in profile["roles"])
                rounds = []
                for index in range(args.rounds):
                    label = "first" if index == 0 else "repeat" if index == 1 else f"round{index}"
                    result = work / f"{label}.json"
                    rounds.append({"label": label, "result": result,
                                   "timeout": args.timeout_ms / 1000 + 120,
                                   "command": [prefix / PATHS["requester"], "--config",
                                               profile["requester"], "--input",
                                               profile["input"], "--output", result]})

                def verify(row, process, path, result_file):
                    del process
                    final = json.loads(result_file.read_bytes())
                    if final.get("schema") != "NDNSF-DI-FINAL-V1" or (
                            final.get("tokenIds") != reference["tokenIds"]):
                        raise RuntimeError("requester token IDs differ from the reference")
                    text = path.read_text()
                    marker = ("NATIVE_STREAM_ORACLE_PASS tokens=" +
                              str(len(reference["tokenIds"])) + " events=" +
                              str(len(reference["tokenIds"])))
                    if marker not in text:
                        raise RuntimeError("requester did not confirm the frozen token stream")
                    row["tokenIds"] = final["tokenIds"]
                    row["finishReason"] = final.get("finishReason")

                run_minindn_sessions(
                    parser, output, work, profile["environments"], receipt,
                    topology=TOPOLOGY, base=BASE, actors=profile["actors"], startup=startup,
                    rounds=rounds, extra_route_prefixes=(SERVICE,),
                    wait_marker=fixture["wait_marker"], verify=verify,
                    actor_cleanup_seconds=args.cleanup_timeout)
                receipt["boundary"] = "actor-cleanup"
                if any(row["forced"] or row["exit"] != 0 for row in receipt["cleanup"]):
                    raise RuntimeError("a native actor failed to drain and exit")
                request_ids = []
                for row in receipt["rounds"]:
                    text = (output / (row["round"] + ".log")).read_text()
                    found = re.findall(
                        r"NDNSF_DI_NATIVE_SELECTION_COMMITTED requestId=(\S+)", text)
                    if len(found) != 1:
                        raise RuntimeError("requester did not commit one Selection")
                    row["requestId"] = found[0]
                    request_ids.append(found[0])
                if len(set(request_ids)) != len(request_ids):
                    raise RuntimeError("request identity repeated across rounds")
                receipt["boundary"] = "requester-statistics"
                requester_stats = work / "user/request-statistics.jsonl"
                shutil.copyfile(requester_stats, output / "requester-statistics.jsonl")
                timing_rows = [json.loads(line) for line in requester_stats.read_text().splitlines()]
                if [entry.get("requestId") for entry in timing_rows] != request_ids:
                    raise RuntimeError("Requester timing does not cover exactly the completed rounds")
                for row, timing in zip(receipt["rounds"], timing_rows):
                    if not timing.get("terminalSeen") or timing.get("observedEvents") != len(reference["tokenIds"]):
                        raise RuntimeError("Requester timing omits the complete token stream")
                    submitted = timing["requestSubmittedSteadyNs"]
                    first = timing["firstTokenEmittedSteadyNs"]
                    last = timing["lastTokenEmittedSteadyNs"]
                    if not 0 < submitted <= first <= last:
                        raise RuntimeError("Requester timing omits token emission boundaries")
                    row["timeToFirstTokenMs"] = (first - submitted) / 1e6
                    if len(reference["tokenIds"]) > 1:
                        row["decodeTokensPerSecond"] = (len(reference["tokenIds"]) - 1) * 1e9 / (last - first)
                        row["interTokenEmissionP50Ms"] = timing["interTokenEmissionP50Ns"] / 1e6
                receipt["boundary"] = "provider-statistics"
                statistics = {}
                for actor, role in profile["roles"].items():
                    stats_path = work / actor / "stats.jsonl"
                    shutil.copyfile(stats_path, output / (actor + "-statistics.jsonl"))
                    statistics[actor] = load_provider_statistics(
                        stats_path, request_ids, args.backend, len(reference["promptTokenIds"]),
                        reference["tokenIds"], role)
                    provider_log = (output / (actor + ".log")).read_text()
                    for row in receipt["rounds"]:
                        if f"NDNSF_DI_GRANT_VERIFIED requestId={row['requestId']} " not in provider_log:
                            raise RuntimeError(f"{actor} did not verify the grant for a round")
                for row in receipt["rounds"]:
                    if args.cut:
                        row["ndnHandoffs"] = SPEC273_MODULE["verify_handoffs"](
                            output, row["round"], len(reference["tokenIds"]))
                    row["validatedEpochs"] = len(reference["tokenIds"])
                receipt["providerStatistics"] = statistics
                receipt["promptTokenIds"] = reference["promptTokenIds"]
                receipt["tokenIds"] = reference["tokenIds"]
            receipt["boundary"] = None
            receipt["status"] = "PREPARED" if args.prepare_only else "PASS"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        receipt["error"] = str(error)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            receipt["failureDetail"] = error.stderr.decode("utf-8", errors="replace")[-2048:]
        print(f"Spec 282 {receipt['boundary']}: {error}", file=sys.stderr)
        return 1
    finally:
        save(output / "result.json", receipt)


if __name__ == "__main__":
    sys.exit(main())
