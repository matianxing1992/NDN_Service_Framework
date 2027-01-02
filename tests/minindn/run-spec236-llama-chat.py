#!/usr/bin/env python3
"""Exercise the installed complete-result chat path with local toy GGUF materials."""

import argparse
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
MODELS = ("toy-alpha", "toy-bravo")
ADAPTER = "gguf-llama-chat"
ABI = "ndnsf-di-gguf-llama-http-v1"
BACKEND = "llama-server-cpu"
CONTEXT_TOKENS = 16
PROMPT = "produce a complete answer"
LEASE_SERVICE = "/Inference/Control/Lease"
RAIN, FORECAST = "Will it rain in Memphis tomorrow?", "Give me tomorrow's Memphis weather forecast."
CACHE, SIMILAR = "Explain NDNSF semantic cache.", "How does NDNSF cache similar LLM answers?"
INFERENCE, PROVIDERS = ("Tell me how distributed inference works.",
                        "Explain distributed inference with providers.")
CACHE_GROUPS = ((RAIN, FORECAST), (CACHE, SIMILAR), (INFERENCE, PROVIDERS))


@dataclass(frozen=True)
class ChatRound:
    label: str
    model: str
    prompt: str = PROMPT
    cached_prompt: str = ""
    system: str = ""
    max_tokens: int = 16
    provider: str = "provider"
    preferred_provider: str = ""
    provider_roster: tuple = ()
    excluded_offer: str = ""
    requester: str = "user"
    expect_live_hint: bool = False


def chat_rounds(semantic_cache, placement_campaign):
    if placement_campaign:
        roster = ("provider", "provider2")
        first_model = MODELS[0]
        groups = CACHE_GROUPS
        rows = []
        for index, (prompt, _) in enumerate(groups, 1):
            rows.append(ChatRound(f"warm-{index}", first_model, prompt, provider="provider2",
                                  provider_roster=("provider2",)))
        for index, (prompt, equivalent) in enumerate(groups, 1):
            rows.extend([
                ChatRound(f"first-cold-{index}", first_model, prompt, preferred_provider="provider",
                          provider_roster=roster),
                ChatRound(f"first-repeat-{index}", first_model, equivalent, cached_prompt=prompt,
                          preferred_provider="provider", provider_roster=roster),
            ])
        for index, (prompt, equivalent) in enumerate(groups, 1):
            rows.extend([
                ChatRound(f"warm-repeat-{index}", first_model, prompt, cached_prompt=prompt,
                          provider="provider2", preferred_provider="provider2",
                          provider_roster=roster),
                ChatRound(f"warm-equivalent-{index}", first_model, equivalent, cached_prompt=prompt,
                          provider="provider2", preferred_provider="provider2",
                          provider_roster=roster),
            ])
        rows.append(ChatRound("warm-unavailable", first_model, FORECAST, cached_prompt=RAIN,
                              preferred_provider="provider2", provider_roster=("provider",)))
        rows.append(ChatRound("warm-not-admitted", first_model, FORECAST,
                              preferred_provider="provider2", provider_roster=roster,
                              excluded_offer="provider2"))
        return rows
    if not semantic_cache:
        return [ChatRound(alias, alias) for alias in MODELS]
    first, second = MODELS
    return [
        ChatRound("rain-cold", first, RAIN),
        ChatRound("rain-equivalent", first, FORECAST, cached_prompt=RAIN),
        ChatRound("rain-unrelated", first, "What does rain symbolize in this poem?"),
        ChatRound("rain-system-miss", first, FORECAST, system="Answer in Spanish."),
        ChatRound("rain-system-hit", first, RAIN, cached_prompt=FORECAST, system="Answer in Spanish."),
        ChatRound("rain-evicted", first, FORECAST),
        ChatRound("rain-changed-limit", first, FORECAST, max_tokens=8),
        ChatRound("rain-changed-model", second, FORECAST, max_tokens=8),
        ChatRound("rain-second-model-hit", second, RAIN, cached_prompt=FORECAST, max_tokens=8),
        ChatRound("cache-cold", first, CACHE),
        ChatRound("cache-equivalent", first, SIMILAR, cached_prompt=CACHE),
        ChatRound("inference-cold", first, INFERENCE),
        ChatRound("inference-equivalent", first, PROVIDERS, cached_prompt=INFERENCE),
    ]


def cache_smoke_rounds(prompts, max_tokens):
    group_by_prompt = {prompt: group for group in CACHE_GROUPS for prompt in group}
    first_prompt = {}
    for index, prompt in enumerate(prompts, 1):
        group = group_by_prompt.get(prompt)
        cached_prompt = first_prompt.get(group, "")
        if group is not None:
            first_prompt.setdefault(group, prompt)
        yield ChatRound(f"chat-{index}", MODELS[0], prompt, cached_prompt, max_tokens=max_tokens)


def gguf_string(value):
    encoded = value.encode()
    return struct.pack("<Q", len(encoded)) + encoded


def prepare_toy_folders(cache_root, tokenizer_digest, sha, digest, canonical_bytes):
    """Create complete byte fixtures that differ in model material."""
    cache_root.mkdir()
    metadata = (
        ("general.architecture", 8, "qwen4exp"),
        ("qwen4exp.block_count", 4, 2),
        ("qwen4exp.context_length", 4, 32),
        ("tokenizer.ggml.eos_token_id", 4, 1),
    )
    entries = []
    for index in range(len(MODELS)):
        shard = bytearray(struct.pack("<4sIQQ", b"GGUF", 3, 1, len(metadata)))
        for key, dtype, value in metadata:
            shard.extend(gguf_string(key) + struct.pack("<I", dtype))
            shard.extend(gguf_string(value) if dtype == 8 else struct.pack("<I", value))
        shard.extend(gguf_string("token_embd.weight"))
        shard.extend(struct.pack("<IQQIQ", 2, 2, 4, 0, 0))
        shard.extend(bytes(-len(shard) % 32))
        shard.extend(struct.pack("<8f", *([float(index)] * 8)))
        manifest = {
            "schema": "ndnsf-di-gguf-folder-v1", "architecture": "qwen4exp",
            "tokenizerDigest": tokenizer_digest, "shards": [
                {"file": "model.gguf", "bytes": len(shard), "digest": sha(shard)}],
        }
        pin = digest(manifest)
        entry = cache_root / pin[7:]
        entry.mkdir()
        (entry / "model.gguf").write_bytes(shard)
        (entry / "cache-identity.json").write_bytes(canonical_bytes(manifest))
        entries.append({"directory": entry, "sourceDigest": pin, "manifest": manifest,
                        "sourceRevision": "toy-v1", "sourceBytes": len(shard)})
    return entries


def byte_tensor_bundle(name, payload):
    """Encode one fixture UInt8 tensor using the NDITB001 framing."""
    key = name.encode()
    return (b"NDITB001" + struct.pack("<II", 1, len(key)) + key +
            struct.pack("<IIqQ", 5, 1, len(payload), len(payload)) + payload)


def prepare_run(work, output, prefix, folder, missing_material, semantic_cache, placement_campaign,
                smoke_rounds=(), *, extra_requesters=None, live_cache_hints=False,
                whole_providers=None):
    net = folder["SPEC273_MODULE"]
    sha, digest, save = (folder[name] for name in ("sha", "digest", "save"))
    trust_fixture = runpy.run_path(str(ROOT / "tests/standalone/run-spec182-native-grant-process.py"))
    env = dict(os.environ, LD_LIBRARY_PATH=f"{prefix}/lib:/usr/local/lib",
               NDNSF_DI_RUNTIME_TIMING="1",
               NDN_LOG="ndn_service_framework.*=INFO:ndnsf.di.*=DEBUG")
    sidecar = output / "toy-llama-server"
    shutil.copyfile(ROOT / "tests/fixtures/llama-server/managed-chat.py", sidecar)
    sidecar.chmod(0o700)
    tokenizer = work / "tokenizer.json"
    tokenizer.write_text("{}")
    tokenizer_digest = sha(tokenizer.read_bytes())
    cache_root = work / "gguf"
    hint_key = work / "requester-cache-hint.key"
    if live_cache_hints:
        hint_key.write_bytes(os.urandom(32))
        hint_key.chmod(0o600)
    caches = prepare_toy_folders(cache_root, tokenizer_digest, sha, digest, net["canonical_bytes"])
    options = SimpleNamespace(
        cut=1 if placement_campaign and not whole_providers else None, strata_profile=None,
        quantization="fixture", context_tokens=CONTEXT_TOKENS,
        model_name=MODELS[0], device_budget_mib=32, gguf_runner=sidecar, threads=1,
        moe_cache_mib=0, runner_timeout_ms=15000, gpu_layers=0, moe_cache_cpu_share_pct=0,
        keep_model_resident=False, report_resident_device_memory=False, prefix=prefix,
        run_for_ms=240000, tokenizer=tokenizer, exact_packet_disk_mib=0, capture_logits=False,
        bootstrap_ms=30000, timeout_ms=60000, ack_timeout_ms=12000, no_progress_ms=15000,
        eos_token_id=1)
    reference = {"tokenizerDigest": tokenizer_digest, "tokenIds": [2], "inputBundle": b""}
    # Reuse the GGUF fixture's trust, grant, signed offer and topology setup.
    # This group runs complete chat rather than token streaming.
    profile = folder["prepare_profile"](
        work, env, trust_fixture, caches[0], tokenizer, reference, BACKEND, options,
        extra_requesters=extra_requesters, whole_providers=whole_providers)
    runtime = {"schema": "ndnsf-di-gguf-chat-runtime-v1", "cache_root": str(cache_root),
               "executable": str(sidecar), "executable_digest": sha(sidecar.read_bytes()),
               "context_tokens": CONTEXT_TOKENS}
    if semantic_cache:
        runtime["semantic_cache"] = {
            "capacity_bytes": 4096 if placement_campaign or smoke_rounds else 370,
            "equivalent_prompts": CACHE_GROUPS}
    runtime_files = {}
    provider_cache_roots = {}
    for actor in profile["roles"]:
        provider_cache = cache_root
        if placement_campaign:
            provider_cache = work / actor / "gguf"
            shutil.copytree(cache_root, provider_cache)
        provider_cache_roots[actor] = provider_cache
        runtime_json = work / actor / "chat-runtime.json"
        runtime_files[actor] = runtime_json
        save(runtime_json, dict(runtime, cache_root=str(provider_cache)))
        provider = profile["commands"][actor]
        for flag in ("--plan", "--manifest", "--roles", "--tokenizer-json"):
            index = provider.index(flag)
            del provider[index:index + 2]
        provider.remove("--offer-has-model")
        provider.extend(("--selection-provisioned", "--gguf-chat-runtime-config", runtime_json))
        registry = work / actor / "trust-root-registry-v1.json"
        trust = json.loads(registry.read_bytes())
        trust["artifactPolicyAuthority"]["acceptedModelFamilies"] = list(MODELS)
        save(registry, trust)
    service = folder["SERVICE"]
    policy = work / "controller" / "policy.conf"
    policy.write_text(policy.read_text().replace(f"    {service}\n",
                                                f"    {service}\n    {LEASE_SERVICE}\n"))

    authority_path = profile["authority"]
    authority = json.loads(authority_path.read_bytes())
    sources = authority["authority"]["publication_sources"] = {}
    original = profile["requester"].read_bytes()
    requester_configs = {}
    for alias, cache in zip(MODELS, caches):
        profile_path = cache["directory"]
        if missing_material and alias == MODELS[-1]:
            profile_path = work / "requester-only-gguf"
            cache["directory"].rename(profile_path)
        pin = cache["sourceDigest"]
        doc = json.loads(original)
        catalog = doc["catalog"]
        if placement_campaign and not whole_providers:
            splitter = catalog["splitter"]
            resources = splitter["resources_by_role"]["Stage0"]
            splitter.update(roles=["Whole"], resources_by_role={"Whole": resources})
            del splitter["cuts"]
        adapter = catalog["model"]["adapter"]
        adapter.update(name=ADAPTER, abi=ABI)
        graph = digest({"schema": "ndnsf-di-gguf-folder-graph-v1", "manifest": pin})
        catalog["model"] = net["model_descriptor"](
            alias, pin, digest({"architecture": "qwen4exp"}), graph, "gguf", "float32",
            adapter, cache["sourceRevision"])
        catalog["source"].update(
            digest=pin, model_manifest_digest=pin, canonical_graph_digest=graph,
            data_name=folder["BASE"] + "/user/model/" + pin[7:], gguf_folder=str(profile_path))
        recipe_pin = digest({"backend_abi": ABI, "context_tokens": CONTEXT_TOKENS})
        catalog["recipe"].update(backend_abi=ABI, artifact_profile_digest=recipe_pin)
        sources[pin] = {"model_name": alias, "model_content_digest": pin,
                        "canonical_source_digest": pin, "artifact_profile_digest": recipe_pin}
        candidate = digest(catalog)
        doc["offer_admission"]["candidate_digest"] = candidate
        doc["offer_admission"]["policy"]["candidateDigest"] = candidate
        doc["limits"]["max_source_bytes"] = cache["sourceBytes"]
        doc["request"].update(generation_mode="TOKEN_DIAGNOSTIC",
                              adapter_composition_digest=digest(adapter),
                              security_policy_digest=sha(policy.read_bytes()))
        if live_cache_hints:
            doc["request"]["chat_cache_hints"] = {
                "key_file": str(hint_key), "equivalent_prompts": CACHE_GROUPS}
        for key in ("tokenizer_digest", "options_file"):
            del doc["request"][key]
        del doc["stream_oracle"]
        config = profile["requester"].with_name(alias + ".json")
        save(config, doc)
        requester_configs[alias] = config
    authority["authority"]["allowed_model_manifests"] = list(sources)
    save(authority_path, authority)

    rounds = []
    expected = {}
    backend_prompts = {}
    for request in smoke_rounds or chat_rounds(semantic_cache, placement_campaign):
        config = requester_configs[request.model]
        if request.requester != "user":
            doc = json.loads(config.read_bytes())
            actual_requester = folder["BASE"] + "/" + request.requester
            doc["core"]["requester_identity"] = actual_requester
            doc["grant"]["requester_private_key_file"] = str(
                profile["requesterKeys"][request.requester])
            doc["statistics_file"] = str(work / request.requester / "request-statistics.jsonl")
            source = doc["catalog"]["source"]
            source["data_name"] = actual_requester + "/model/" + source["digest"][7:]
            candidate = digest(doc["catalog"])
            doc["offer_admission"]["candidate_digest"] = candidate
            doc["offer_admission"]["policy"]["candidateDigest"] = candidate
            config = work / request.requester / (request.label + ".json")
            save(config, doc)
        if placement_campaign:
            doc = json.loads(config.read_bytes())
            native_request = doc["request"]
            native_request["provider_names"] = [
                folder["BASE"] + "/" + actor for actor in request.provider_roster]
            if request.preferred_provider:
                native_request["preferred_providers_by_role"] = {
                    "Whole": folder["BASE"] + "/" + request.preferred_provider}
            if request.excluded_offer:
                offers = doc["offer_admission"]
                excluded = folder["BASE"] + "/" + request.excluded_offer
                entries = offers["policy"]["entries"]
                remaining = []
                for entry in entries:
                    if entry["provider"] == excluded:
                        del offers["public_key_files"][entry["signerKeyId"]]
                    else:
                        remaining.append(entry)
                offers["policy"]["entries"] = remaining
            config = config.with_name(request.label + ".json")
            save(config, doc)
        input_path = work / (request.label + ".input")
        result = output / (request.label + ".output")
        messages = []
        if request.system:
            messages.append({"role": "system", "content": request.system})
        messages.append({"role": "user", "content": request.prompt})
        body = {"model": request.model, "messages": messages}
        content = request.model
        if semantic_cache:
            body.update(user="ndnsf-semantic-cache-test", max_tokens=request.max_tokens)
            answered_prompt = request.cached_prompt or request.prompt
            content = f"{request.model}|{answered_prompt}|{request.max_tokens}|{request.system}"
        input_path.write_bytes(byte_tensor_bundle("chat_request", json.dumps(body).encode()))
        expected[request.label] = byte_tensor_bundle("chat_response", json.dumps(
            {"choices": [{"message": {"content": content}}]}).encode())
        failure = ""
        if missing_material and request.model == MODELS[-1]:
            failure = "DI_GGUF_FOLDER_DIRECTORY"
        if request.excluded_offer:
            failure = "DI_NATIVE_OFFER_REJECTED"
        if not request.cached_prompt and not failure:
            cache_entry = caches[MODELS.index(request.model)]["directory"].name
            material_dir = provider_cache_roots[request.provider] / cache_entry
            backend_prompts.setdefault(material_dir, []).append(request.prompt)
        rounds.append({"label": request.label, "result": result, "timeout": 90,
                       "config": config, "input": input_path,
                       "provider": request.provider, "requester": request.requester,
                       "failure": failure,
                       "providerRoster": [folder["BASE"] + "/" + actor
                                          for actor in request.provider_roster],
                       "cacheHit": bool(request.cached_prompt),
                       "expectLiveHint": request.expect_live_hint,
                       "command": [prefix / folder["PATHS"]["requester"], "--config", config,
                                   "--input", input_path, "--output", result]})
    return (profile, caches, rounds, expected, backend_prompts, runtime_files,
            trust_fixture["wait_marker"])


def restore_repo_cache(work, prefix, caches, provider_runtime, env, receipt, sha):
    tool = prefix / "bin/di-prepare-model-cache"
    repo = work / "model-repo"
    source = work / "gguf"
    provider_cache = work / "provider-gguf"
    manifests = work / "manifests"
    manifests.mkdir()
    evidence = {"toolDigest": sha(tool.read_bytes()), "models": []}
    receipt["repoCache"] = evidence

    def command(manifest, mode, directory, *, digest=None, source_bytes=None, repo_root=repo):
        args = [str(tool), "--gguf-manifest", str(manifest), "--gguf-repo-dir", str(repo_root),
                "--producer", "/example/hello/user", mode, str(directory)]
        if digest is not None:
            args.extend(["--source-digest", digest, "--max-source-bytes", str(source_bytes)])
        return subprocess.run(
            args, env=env, text=True, capture_output=True, timeout=30)

    def require_result(process):
        if process.returncode != 0:
            raise RuntimeError(process.stderr)
        return json.loads(process.stdout)

    for cache in caches:
        name = cache["directory"].name
        manifest = manifests / (name + ".json")
        shutil.copyfile(cache["directory"] / "cache-identity.json", manifest)
        if not evidence["models"]:
            denied = work / "admission-rejected"
            digest = cache["sourceDigest"]
            size = cache["sourceBytes"]
            for model_pin, budget, error in (
                    ("sha256:" + "0" * 64, size, "DI_GGUF_FOLDER_MANIFEST_DIGEST"),
                    (digest, size - 1, "DI_GGUF_FOLDER_SHARD_IDENTITY")):
                failed = command(manifest, "--cache-root", denied,
                                 digest=model_pin, source_bytes=budget)
                if (failed.returncode != 1 or failed.stderr.strip() != error
                        or denied.exists() or repo.exists()):
                    raise RuntimeError("inadmissible manifest started GGUF staging")
                evidence.setdefault("admissionRejections", []).append(error)
            missing = command(manifest, "--cache-root", provider_cache,
                              digest=digest, source_bytes=size)
            evidence["missingArtifact"] = missing.stderr.strip()
            if (missing.returncode != 1 or "repo-artifact-not-found:" not in missing.stderr
                    or any(provider_cache.iterdir())):
                raise RuntimeError("missing Repo material created a visible cache entry")
        publication = require_result(command(manifest, "--gguf-source-dir", cache["directory"]))
        expected = cache["manifest"]["shards"]
        if [(row["digest"], row["bytes"]) for row in publication["objects"]] != [
                (row["digest"], row["bytes"]) for row in expected]:
            raise RuntimeError("Repo publication did not commit the declared shards")
        names = [row["name"].replace("/8=", "/") for row in publication["objects"]]
        if names != [f"/example/hello/user/model/gguf/{name}/{row['file']}" for row in expected]:
            raise RuntimeError("Repo publication did not retain the Producer-owned names")
        evidence["models"].append({"digest": cache["sourceDigest"],
                                   "bytes": cache["sourceBytes"], "manifest": str(manifest),
                                   "publication": publication})
    shutil.rmtree(source)  # Remove the fixture publisher's copy before reopening the Repo.
    for model in evidence["models"]:
        for cache_root in (source, provider_cache):
            restored = require_result(command(model["manifest"], "--cache-root", cache_root,
                                              digest=model["digest"], source_bytes=model["bytes"]))
            directory = Path(restored["directory"])
            files = json.loads(Path(model["manifest"]).read_bytes())["shards"]
            if (restored["sourceDigest"] != model["digest"] or directory.parent != cache_root
                    or any(sha((directory / row["file"]).read_bytes()) != row["digest"]
                           for row in files)):
                raise RuntimeError("restored model has a different identity")
            model.setdefault("restored", []).append(restored["directory"])
    unused = work / "unavailable-repo"
    first = evidence["models"][0]
    warm = require_result(command(first["manifest"], "--cache-root", provider_cache,
                                  digest=first["digest"], source_bytes=first["bytes"],
                                  repo_root=unused))
    if unused.exists() or warm["directory"] != first["restored"][1]:
        raise RuntimeError("validated warm cache unexpectedly opened a Repo")
    evidence["warmCacheWithoutRepo"] = warm["sourceDigest"]
    runtime = json.loads(provider_runtime.read_bytes())
    runtime["cache_root"] = str(provider_cache)
    provider_runtime.write_text(json.dumps(runtime))
    return provider_cache


def run_group(output, prefix, folder, *, missing_material=False, semantic_cache=False,
              placement_campaign=False, repo_cache=False, smoke_rounds=(), min_cache_hits=0,
              backend_delay_ms=0, extra_requesters=None, live_cache_hints=False):
    output.mkdir()
    work = output / "work"
    work.mkdir()
    sha, save = (folder[name] for name in ("sha", "save"))
    receipt = {"status": "UNQUALIFIED", "boundary": "prepare"}
    try:
        profile, caches, rounds, expected, backend_prompts, runtime_files, wait_marker = prepare_run(
            work, output, prefix, folder, missing_material, semantic_cache, placement_campaign,
            smoke_rounds, extra_requesters=extra_requesters, live_cache_hints=live_cache_hints)
        if backend_delay_ms:
            (output / "toy-llama-server.delay-ms").write_text(str(backend_delay_ms))
        if repo_cache:
            receipt["boundary"] = "repo-cache-staging"
            cache_root = restore_repo_cache(work, prefix, caches, runtime_files["provider"],
                                            profile["environments"]["user"], receipt, sha)
            backend_prompts = {cache_root / directory.name: prompts
                               for directory, prompts in backend_prompts.items()}
        receipt["artifactDigests"] = {
            name: sha((prefix / folder["PATHS"][name]).read_bytes())
            for name in ("library", "requester", "provider", "controller", "authority")}
        receipt["fixtureDigest"] = sha((output / "toy-llama-server").read_bytes())
        if smoke_rounds:
            receipt["toyBackendDelayMs"] = backend_delay_ms
        receipt["launcherDigest"] = sha(Path(__file__).read_bytes())
        receipt["configurationDigests"] = {
            "topology": sha(folder["TOPOLOGY"].read_bytes()),
            "policy": sha((work / "controller" / "policy.conf").read_bytes()),
            "authority": sha(profile["authority"].read_bytes()),
            "runtime": {actor: sha(path.read_bytes()) for actor, path in runtime_files.items()},
        }
        receipt["requests"] = [
            {"round": item["label"], "configurationDigest": sha(item["config"].read_bytes()),
             "inputDigest": sha(item["input"].read_bytes())}
            for item in rounds]
        receipt["sourceDigests"] = [item["sourceDigest"] for item in caches]
        startup = [(actor, marker, profile["commands"][actor], 60) for actor, marker in (
            ("controller", "ServiceController started"),
            ("authority", "NATIVE_GRANT_AUTHORITY_READY"))]
        startup.extend((actor, "NDNSF_DI_NATIVE_PROVIDER_READY", profile["commands"][actor], 60)
                       for actor in profile["roles"])
        expected_rounds = {item["label"]: item for item in rounds}
        failed_round = rounds[-1] if rounds[-1]["failure"] else None

        def acknowledged_providers(log_text, request_id):
            return set(re.findall(
                rf"type=ACK validated=true packetPresent=true packetName=(\S+)/NDNSF/ACK/"
                rf"\S+{re.escape(request_id)} ", log_text))

        def verify(row, _process, log, result):
            payload = result.read_bytes()
            if payload != expected[row["round"]]:
                raise RuntimeError("complete chat result differs from the fixture oracle")
            row["oracle"] = "complete chat response bytes"
            row["resultDigest"] = sha(payload)
            if smoke_rounds:
                row["responseBytes"] = len(payload) - len(byte_tensor_bundle("chat_response", b""))
            text = log.read_text()
            request_id, = re.findall(r"^NATIVE_REQUEST_SUCCEEDED request=(\S+) ", text, re.M)
            expected_round = expected_rounds[row["round"]]
            actor = expected_round["provider"]
            expected_provider = folder["BASE"] + "/" + actor
            receipts = re.findall(
                rf"type=RESPONSE validated=true packetPresent=true packetName=(\S+{re.escape(request_id)}) ",
                text)
            if len(receipts) != 1 or not receipts[0].startswith(expected_provider + "/NDNSF/"):
                raise RuntimeError(f"unexpected signed response Producer for {row['round']}")
            row["provider"] = expected_provider
            row["requestId"] = request_id
            if extra_requesters:
                requester = folder["BASE"] + "/" + expected_round["requester"]
                if not any(f"packetName={receipts[0]} " in line and
                           f"requesterName={requester} " in line for line in text.splitlines()):
                    raise RuntimeError(f"unexpected signed response Requester for {row['round']}")
                row["requester"] = requester
            if placement_campaign:
                acknowledgements = acknowledged_providers(text, request_id)
                if not set(expected_round["providerRoster"]) <= acknowledgements:
                    raise RuntimeError(f"missing signed candidate ACK for {row['round']}")
                row["acknowledgedProviders"] = sorted(acknowledgements)
            if live_cache_hints:
                hints = re.findall(
                    r"NDNSF_DI_LLAMA_CACHE_HINT status=hit requestId=\S+ provider=(\S+)", text)
                if hints != ([expected_provider] if expected_round["expectLiveHint"] else []):
                    raise RuntimeError(f"unexpected live cache hint for {row['round']}")
                row["liveCacheHint"] = hints[0] if hints else None
                if row["round"] in {"seed", "changed-options"} and not re.search(
                        rf"NDNSF_DI_LLAMA_CACHE_HINT status=miss requestId=\S+ "
                        rf"provider={re.escape(expected_provider)}\s", text):
                    raise RuntimeError(f"missing authenticated cache miss for {row['round']}")

        try:
            folder["run_minindn_sessions"](
                argparse.ArgumentParser(), output, work, profile["environments"], receipt,
                actors=profile["actors"], topology=folder["TOPOLOGY"], startup=startup,
                rounds=rounds, wait_marker=wait_marker, verify=verify)
        except RuntimeError:
            rows = receipt.get("rounds", [])
            if (failed_round is None or len(rows) != len(rounds) or
                    rows[-1]["round"] != failed_round["label"] or rows[-1]["exit"] != 1):
                raise
            text = (output / (failed_round["label"] + ".log")).read_text()
            terminal, = re.findall(r"^NDNSF_DI_REQUEST_TERMINAL (.+)$", text, re.M)
            terminal = json.loads(terminal)
            if failed_round["failure"] not in terminal["message"]:
                raise
            if failed_round["result"].exists():
                raise RuntimeError("rejected request produced a result")
            if missing_material:
                if any((work / "requester-only-gguf" / name).exists()
                       for name in ("model.pid", "model.requests")):
                    raise RuntimeError("material rejection started the sidecar")
            else:
                acknowledgements = acknowledged_providers(text, terminal["requestId"])
                if (terminal["boundary"] != "ACK_CLOSED" or
                        not set(failed_round["providerRoster"]) <= acknowledgements):
                    raise RuntimeError("expected an offer admission failure with both ACKs")
                rows[-1]["acknowledgedProviders"] = sorted(acknowledgements)
            rows[-1].update(oracle=failed_round["failure"], requestId=terminal["requestId"])
        else:
            if failed_round:
                raise RuntimeError("expected request rejection")
        receipt["boundary"] = "provider-oracle"
        log = "".join((output / (actor + ".log")).read_text() for actor in profile["roles"])
        ready = [line for line in log.splitlines() if "NDNSF_DI_NATIVE_PROVIDER_READY " in line]
        if len(ready) != len(profile["roles"]) or any("activeRoles=0" not in line for line in ready):
            raise RuntimeError("expected one role-free startup for each Provider")
        admissions = len(rounds) - bool(failed_round and not missing_material)
        if (log.count("stage=GRANT_VERIFIED status=observed") != admissions or
                log.count("stage=LEASE_ACTIVATION_DONE ") != admissions):
            raise RuntimeError("expected a verified grant and active lease for each request")
        completions = len(rounds) - bool(failed_round)
        if log.count("stage=EXECUTION_COMPLETED status=observed") != completions:
            raise RuntimeError("wrong number of completed Provider executions")
        for row in receipt["cleanup"]:
            expected_exit = int(bool(failed_round and row["actor"] == failed_round["label"]))
            if row["forced"] or row["exit"] != expected_exit:
                raise RuntimeError(f"unexpected cleanup outcome for {row['actor']}")
        backend_calls = 0
        for model, expected_prompts in backend_prompts.items():
            prompts = (model / "model.requests").read_text().splitlines()
            if prompts != expected_prompts:
                raise RuntimeError(f"unexpected chat completion requests in {model}: {prompts!r}")
            backend_calls += len(prompts)
            pids = [int(pid) for pid in (model / "model.pids").read_text().splitlines()]
            if not pids or any(Path(f"/proc/{pid}").exists() for pid in pids):
                raise RuntimeError("managed sidecar still running")
        if semantic_cache:
            hits = log.count("NDNSF_DI_LLAMA_CACHE status=hit ")
            misses = log.count("NDNSF_DI_LLAMA_CACHE status=miss ")
            if hits != completions - backend_calls or misses != backend_calls:
                raise RuntimeError("Provider cache observations disagree with the HTTP peer")
            receipt["responseCache"] = {"hits": hits, "misses": misses,
                                        "backendChatCalls": backend_calls}
            statuses = {}
            for status, request_id in re.findall(
                    r"NDNSF_DI_LLAMA_CACHE status=(hit|miss) requestId=(\S+)", log):
                if request_id in statuses:
                    raise RuntimeError("duplicate Provider cache observation")
                statuses[request_id] = status
            for row in receipt["rounds"]:
                if row["exit"] != 0:
                    if row["requestId"] in statuses:
                        raise RuntimeError("rejected offer reached the response cache")
                    continue
                expected_status = "hit" if expected_rounds[row["round"]]["cacheHit"] else "miss"
                if statuses.get(row["requestId"]) != expected_status:
                    raise RuntimeError(f"wrong cache outcome for {row['round']}")
                row["cacheStatus"] = expected_status
            if hits < min_cache_hits:
                raise RuntimeError(f"expected at least {min_cache_hits} cache hits, observed {hits}")
        receipt.update(status="PASS", boundary="complete")
    finally:
        save(output / "result.json", receipt)


def run_cache_isolation(output, prefix, folder):
    requester = "cache-user"
    rounds = (
        ChatRound("first-miss", MODELS[0], RAIN),
        ChatRound("second-miss", MODELS[0], FORECAST, requester=requester),
        ChatRound("first-hit", MODELS[0], FORECAST, cached_prompt=RAIN),
        ChatRound("second-hit", MODELS[0], RAIN, cached_prompt=FORECAST, requester=requester),
    )
    run_group(output, prefix, folder, semantic_cache=True, smoke_rounds=rounds,
              extra_requesters={requester: "provider1"})


def run_cache_smoke(prefix, output, prompts, max_tokens, *, min_cache_hits=0, backend_delay_ms=0):
    os.umask(0o077)
    rounds = tuple(cache_smoke_rounds(prompts, max_tokens))
    output.mkdir()
    folder = runpy.run_path(str(ROOT / "tests/minindn/run-spec282-gguf-folder.py"))
    group = output / "cache-network"
    # MiniNDN's own parser must not see the experiment options.
    old_argv = sys.argv
    sys.argv = old_argv[:1]
    try:
        run_group(group, prefix, folder, semantic_cache=True, smoke_rounds=rounds,
                  min_cache_hits=min_cache_hits, backend_delay_ms=backend_delay_ms)
    finally:
        sys.argv = old_argv
    return json.loads((group / "result.json").read_bytes())


def run_cache_selection_campaign(prefix, output, prompts, max_tokens, *,
                                 backend_delay_ms=0, warm_provider="provider-b"):
    group_by_prompt = {prompt: index for index, group in enumerate(CACHE_GROUPS)
                       for prompt in group}
    if not prompts or any(prompt not in group_by_prompt for prompt in prompts):
        raise ValueError("the selection campaign requires prompts from its toy equivalence groups")

    roster = ("provider", "provider2")
    if warm_provider == "provider-a":
        warm, cold = roster
    else:
        cold, warm = roster
    selected_model = MODELS[0]
    warmed = {}
    cold_cache = {}
    rounds = []
    for prompt in prompts:
        group = group_by_prompt[prompt]
        if group not in warmed:
            warmed[group] = prompt
            rounds.append(ChatRound(f"seed-{group}", selected_model, prompt, max_tokens=max_tokens,
                                    provider=warm, provider_roster=(warm,)))
    for index, prompt in enumerate(prompts):
        rounds.append(ChatRound(f"semantic-cache-aware-{index}", selected_model, prompt,
                                cached_prompt=warmed[group_by_prompt[prompt]], max_tokens=max_tokens,
                                provider=warm, provider_roster=roster, expect_live_hint=True))
    # Keep the fixed Provider cold for the live comparison and the baseline start.
    for index, prompt in enumerate(prompts):
        group = group_by_prompt[prompt]
        rounds.append(ChatRound(f"first-provider-{index}", selected_model, prompt,
                                cached_prompt=cold_cache.get(group, ""), max_tokens=max_tokens,
                                provider=cold, preferred_provider=cold, provider_roster=roster))
        cold_cache.setdefault(group, prompt)

    folder = runpy.run_path(str(ROOT / "tests/minindn/run-spec282-gguf-folder.py"))
    old_argv = sys.argv
    sys.argv = old_argv[:1]
    try:
        run_group(output, prefix, folder, semantic_cache=True, placement_campaign=True,
                  smoke_rounds=rounds, backend_delay_ms=backend_delay_ms, live_cache_hints=True)
    finally:
        sys.argv = old_argv
    return json.loads((output / "result.json").read_bytes())


def main(argv=None, *, network_smoke=False, include_repo_cache=False):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path, help="installed native stack prefix")
    parser.add_argument("--output-dir", required=True, type=Path, help="new evidence directory")
    if network_smoke:
        parser.add_argument("--prompts", default="|".join((RAIN, FORECAST, CACHE, SIMILAR)),
                            help="pipe-separated toy requests sent in order")
        parser.add_argument("--max-tokens", type=int, default=64)
        parser.add_argument("--min-cache-hits", type=int, default=1)
    elif not include_repo_cache:
        cases = parser.add_mutually_exclusive_group()
        cases.add_argument("--repo-cache", action="store_true", help=
                           "run both toy models from distinct caches restored from a reopened Repo")
        cases.add_argument("--cache-isolation", action="store_true", help=
                           "send equivalent prompts from two authenticated Requesters")
        cases.add_argument("--live-cache-hints", action="store_true", help=
                           "check signed live cache hints with two local toy Providers")
    args = parser.parse_args(argv)
    if network_smoke:
        prompts = [prompt.strip() for prompt in args.prompts.split("|") if prompt.strip()]
        if not prompts or any("\n" in prompt or "\r" in prompt for prompt in prompts):
            parser.error("--prompts must contain single-line prompts")
        if args.max_tokens <= 0 or args.min_cache_hits < 1:
            parser.error("--max-tokens and --min-cache-hits must be positive")
    if os.geteuid() != 0:
        parser.error("MiniNDN requires root")
    prefix = args.prefix.resolve(strict=True)
    output = args.output_dir.resolve()
    if network_smoke:
        result = run_cache_smoke(prefix, output, prompts, args.max_tokens,
                                 min_cache_hits=args.min_cache_hits)
        counts = result["responseCache"]
        print("LLAMA_SERVER_SEMANTIC_CACHE_NETWORK_SMOKE_SUMMARY",
              f"tmpdir={output / 'cache-network'} requests={len(prompts)}",
              f"user_successes={len(result['rounds'])} provider_cache_hits={counts['hits']}",
              f"provider_misses={counts['misses']} backend_calls={counts['backendChatCalls']} passed=1")
        return 0
    os.umask(0o077)
    output.mkdir()
    folder = runpy.run_path(str(ROOT / "tests/minindn/run-spec282-gguf-folder.py"))
    # MiniNDN's own parser must not see the experiment options.
    old_argv = sys.argv
    sys.argv = old_argv[:1]
    try:
        repo_only = getattr(args, "repo_cache", False)
        isolation_only = getattr(args, "cache_isolation", False)
        live_only = getattr(args, "live_cache_hints", False)
        if not (repo_only or isolation_only or live_only):
            run_group(output / "two-models", prefix, folder)
            run_group(output / "missing-material", prefix, folder, missing_material=True)
            run_group(output / "semantic-cache", prefix, folder, semantic_cache=True)
            run_group(output / "cache-placement", prefix, folder, semantic_cache=True,
                      placement_campaign=True)
        if live_only:
            roster = ("provider", "provider2")
            first = MODELS[0]
            run_group(output / "live-cache-hints", prefix, folder, semantic_cache=True,
                      placement_campaign=True, live_cache_hints=True, min_cache_hits=1,
                      smoke_rounds=(
                          ChatRound("seed", first, RAIN, provider="provider2",
                                    provider_roster=("provider2",)),
                          ChatRound("live-hit", first, FORECAST, cached_prompt=RAIN,
                                    provider="provider2", provider_roster=roster,
                                    expect_live_hint=True),
                          ChatRound("changed-options", first, FORECAST, max_tokens=8,
                                    provider="provider2", provider_roster=("provider2",)),
                          ChatRound("explicit-preference", first, FORECAST,
                                    preferred_provider="provider", provider_roster=roster),
                      ))
        if not (repo_only or live_only):
            run_cache_isolation(output / "cache-isolation", prefix, folder)
        if repo_only or include_repo_cache:
            run_group(output / "repo-cache", prefix, folder, repo_cache=True)
    finally:
        sys.argv = old_argv
    print(f"LLAMA_SERVER_NATIVE_TOY_MININDN_OK evidence={output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
