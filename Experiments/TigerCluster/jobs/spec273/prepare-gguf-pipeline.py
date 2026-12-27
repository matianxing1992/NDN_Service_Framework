#!/usr/bin/env python3
"""Render a MiniNDN or Slurm GGUF deployment and ask the native indexer to verify the stage plan."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import sys


CHECKOUT = Path(__file__).resolve().parents[4]
CPU_BACKEND = "deepseek-v41-gguf-cpu"
CUDA_BACKEND = "deepseek-v41-gguf-cuda"
ABIS = {CPU_BACKEND: "ndnsf-deepseek-v41-gguf-cpu-v1",
        CUDA_BACKEND: "ndnsf-deepseek-v41-gguf-cuda-experts-v2"}
ROLES = ("Stage0", "Stage1")
REQUESTER_SCHEMA = "ndnsf-di-native-requester-v1"
EPOCH = "epoch-1"
BLOCK_CAPTURE_FORMAT = "blocks-v1"
BLOCK_CAPTURE_MAX_REQUEST_BYTES = 256 << 20
MAX_BLOCK_PROMPT_TOKENS = 127
MAX_CONTEXT_TOKENS = 512
SHA256_FORMAT = re.compile(r"sha256:[0-9a-f]{64}")


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def digest(data):
    return "sha256:" + hashlib.sha256(data).hexdigest()


def identity(value):
    return digest(canonical(value).encode("utf-8"))


def read(path):
    return json.loads(Path(path).read_bytes())


def block_capture_prompt_tokens(profile):
    """Validate the frozen prompt before creating identities or deployment state."""
    oracle = profile["oracle"]
    if "captureFormat" not in oracle:
        return None
    if oracle["captureFormat"] != BLOCK_CAPTURE_FORMAT:
        raise ValueError("unsupported GGUF capture format")
    position = oracle.get("positionPolicyDigest")
    if not isinstance(position, str) or not SHA256_FORMAT.fullmatch(position):
        raise ValueError("GGUF positionPolicyDigest must be sha256:<64 lowercase hex>")
    if not isinstance(oracle.get("layerOracle"), dict) or not oracle["layerOracle"]:
        raise ValueError("block capture requires the layerOracle profile")
    vocabulary = oracle.get("vocabularySize")
    if type(vocabulary) is not int or vocabulary <= 0 or (
            profile["layer_count"] == 40 and vocabulary != 129280):
        raise ValueError("invalid GGUF block capture vocabularySize")
    workload = profile["workload"]
    tokens = workload.get("prompt_token_ids")
    if (not isinstance(tokens, list) or not 1 <= len(tokens) <= MAX_BLOCK_PROMPT_TOKENS or
            any(type(token) is not int or not 0 <= token < vocabulary for token in tokens)):
        raise ValueError("GGUF prompt_token_ids must be 1..127 integers inside the vocabulary")
    if type(workload.get("prompt_tokens")) is not int or workload["prompt_tokens"] != len(tokens):
        raise ValueError("GGUF prompt_tokens does not match prompt_token_ids")
    contexts = [stage["cpu_limits"]["context_tokens"] for stage in profile["stages"]]
    if any(type(n) is not int or not len(tokens) + 2 <= n <= MAX_CONTEXT_TOKENS for n in contexts):
        raise ValueError("GGUF context_tokens must accommodate the prompt and both appends")
    if len(set(contexts)) != 1:
        raise ValueError("GGUF stage context_tokens differ")
    return tokens


def request_turns(root, workload, options, *, blocks):
    # The comparator bounds the whole directory. Two block captures can exceed it.
    names = ("first",) if blocks else ("first", "repeat")
    turns = [dict(input_file=workload["input"], options_file=str(options),
                  output_file=str(root / "output" / (name + ".json"))) for name in names]
    # independent_requests is the native two-turn mode.
    return turns, len(turns) == 2


def render(profile, root, operator):
    quantization = profile["quantization"]
    if not isinstance(quantization, str) or not re.fullmatch(r"[A-Za-z0-9.=-]+", quantization):
        raise ValueError("GGUF quantization must be an NDN model path atom")
    sys.path.insert(0, str(CHECKOUT / "Experiments"))
    base = runpy.run_path(str(CHECKOUT / "Experiments/prepare-native-deployment.py"))
    credentials = runpy.run_path(str(CHECKOUT / "tests/fixtures/spec242/prepare-deployment.py"))
    workload = profile["workload"]
    write = base["write_json"]
    deployment_id = profile["id"]
    if not re.fullmatch(r"[a-z][a-z0-9-]{0,47}", deployment_id):
        raise ValueError("invalid GGUF deployment ID")
    gpu_type = profile.get("platform", {}).get("slurm", {}).get("gpu", {}).get("type")
    gpu_token = {"rtx_6000": "rtx6000", "rtx_5000": "rtx5000"}.get(gpu_type)
    if gpu_token is not None and "-" + gpu_token not in deployment_id:
        raise ValueError("GGUF deployment ID does not match requested GPU type")
    namespace = "/ndnsf-di/spec273/" + deployment_id
    network = dict(group=namespace + "/group", service=namespace + "/infer",
                   artifact_service=namespace + "/grants")
    platform, release = profile["platform"], profile["release"]
    if platform["kind"] not in ("slurm-apptainer", "minindn"):
        raise ValueError("the GGUF pipeline profile requires Slurm Apptainer or MiniNDN")
    local_platform = platform["kind"] == "minindn"
    prefix = Path(release["prefix"])
    native_prefix = prefix / "bin"
    scratch = Path("/tmp") / ("ndnsf-di-" + deployment_id)
    nodes = profile["nodes"]
    if not nodes or len({node["id"] for node in nodes}) != len(nodes):
        raise ValueError("expected distinct allocation nodes")
    for node in nodes:
        node["nfd"]["socket"] = str(scratch / "sockets" / (node["id"] + ".sock"))

    def native_command(home, argv, inputs=()):
        if local_platform:
            return [str(item) for item in argv]
        return base["slurm_image_command"](profile, home, argv, inputs, env=os.environ)

    stages = profile["stages"]
    if tuple(stage["role"] for stage in stages) != ROLES:
        raise ValueError("expected ordered Stage0 and Stage1")
    block_prompt_ids = block_capture_prompt_tokens(profile)
    backends = {}
    actors = [dict(id=name, kind=kind, node=nodes[0]["id"], resources=dict(cpus=1))
              for name, kind in (("controller", "controller"), ("authority", "artifact-authority"),
                                 ("requester", "requester"))]
    for stage, role in zip(stages, ROLES):
        gpu = stage.get("device")
        backends[role] = backend = CUDA_BACKEND if gpu else CPU_BACKEND
        if bool(gpu) != ("cuda_limits" in stage):
            raise ValueError("CUDA limits and device must be specified together")
        capture = ("h." + str(profile["cut"]) + ",pre_mix." + str(profile["cut"])
                   if role == ROLES[0] else "logits")
        parameters = {"roles": role, "offer-backend": backend, "offer-can-provision": True,
                      "offer-has-model": True, "capture-complete-kv-state": True,
                      "capture-logits-output": capture}
        if block_prompt_ids is not None:
            parameters.update({"capture-gguf-blocks": True,
                               "capture-max-request-bytes": BLOCK_CAPTURE_MAX_REQUEST_BYTES})
        actors.append(dict(id=role.lower(), kind="provider", node=stage["node"],
            resources=dict(cpus=stage["cpu_limits"]["threads"], gpu_devices=[gpu] if gpu else [],
                           allow_sharing=False), parameters=parameters))
    identities = {actor["id"]: namespace + "/" + actor["id"] for actor in actors}
    placements = {role: identities[role.lower()] for role in ROLES}
    for actor in actors:
        actor["identity"] = identities[actor["id"]]
    network["routes"] = [
        {"from": node["id"], "to": other["id"], "prefix": prefix_name}
        for node in nodes for other in nodes if node["id"] != other["id"]
        for prefix_name in (network["group"], *(actor["identity"] for actor in actors
                                               if actor["node"] == other["id"]))]

    material = profile["material"]
    pin = material["pin"]
    model_digest = digest(Path(material["manifest"]).read_bytes())
    if model_digest != material["manifest_digest"]:
        raise ValueError("GGUF source manifest digest mismatch")
    tokenizer = Path(workload["tokenizer"])
    tokenizer_digest = digest(tokenizer.read_bytes())
    if tokenizer_digest != workload["tokenizer_digest"]:
        raise ValueError("GGUF tokenizer digest mismatch")
    input_bytes = Path(workload["input"]).read_bytes()
    if digest(input_bytes) != workload["input_digest"]:
        raise ValueError("GGUF input bundle digest mismatch")
    if block_prompt_ids is not None and input_bytes != base["encode_native_input_bundle"](
            block_prompt_ids):
        raise ValueError("GGUF input bundle does not encode prompt_token_ids")
    prompt_ids = workload.get("prompt_token_ids", [workload["prompt_tokens"]])
    graph = identity(dict(schema="ndnsf-di-deepseek41-gguf-text-graph-v1",
                          materialIndexDigest=pin))
    model_name = profile["model_name"]
    # Match nativeProtectedModelFamily for a single-component /Model/<family> name.
    protected_family = re.sub(r"^/Model/([^/]+)$", r"\1", model_name)
    schema = identity("ndnsf-di-deepseek-v41-gguf-pipeline-v1")
    adapter = dict(name="deepseek-v41", version="1", state_digest=schema, abi=ABIS[CPU_BACKEND],
                   model_formats=["gguf"], tasks=["task"], backends=list(ABIS),
                   precisions=["float32"], graph_inspectable=True, splittable=True,
                   deterministic_analysis=True)
    for kind in ("input", "options", "result", "graph", "split", "state"):
        adapter[kind + "_schema_digest"] = schema
    artifact_profile = identity({"stages": stages, "cut": profile["cut"]})
    catalog = dict(schema="ndnsf-di-native-request-catalog-v1",
        model=dict(model_name=model_name, content_digest=pin, semantics_digest=schema,
                   graph_digest=graph, model_format="gguf", precision="float32", adapter=adapter,
                   source_revision=profile["source_revision"]),
        source=dict(data_name=identities["requester"] + "/model/" + pin[7:],
                    digest=pin, model_manifest_digest=model_digest, canonical_graph_digest=graph,
                    gguf_material_index=material["index"], gguf_role_index=material["inventory"],
                    gguf_metadata_directory=material["metadata"]),
        splitter=dict(kind="DEEPSEEK_V41_GGUF", roles=list(ROLES), cuts=[profile["cut"]],
                      resources_by_role={stage["role"]: dict(stage["budget"],
                          backends=[backends[stage["role"]]]) for stage in stages}),
        recipe=dict(artifact_profile_digest=artifact_profile, protection_epoch=EPOCH,
                    backend_abi_by_role={role: ABIS[backend] for role, backend in backends.items()},
                    quantization=quantization), input_format="OPAQUE",
        max_payload_bytes=4096)
    max_source_bytes = int(material["metadata_budget_bytes"])
    max_prepared_bytes = int(profile.get(
        "max_prepared_bytes", 2 * max_source_bytes + (256 << 20)))
    limits = dict(bootstrap_ms=120000, max_source_bytes=max_source_bytes,
                  max_assembled_bytes=1 << 20,
                  max_prepared_bytes=max_prepared_bytes, max_prepared_entries=8)
    root.mkdir(mode=0o700)
    if not local_platform:
        base["check_slurm_image_inputs"](profile, CHECKOUT / "Experiments", os.environ, seconds=600)
    environments, certificates, trust = credentials["prepare_identities"](
        root, prefix, namespace, network["group"], actors, native_command=native_command)
    credentials["prepare_file_keyrings"](root, actors, "gguf-model")
    provider_roles = {role.lower(): [role] for role in ROLES}
    policy = root / "controller-policy.info"
    policy.write_text(base["policy_text"](identities, network, provider_roles),
                      encoding="utf-8")
    key_root = root / "artifact-keys"
    key_root.mkdir(mode=0o700)
    openssl = shutil.which("openssl")
    if not openssl:
        raise ValueError("openssl is required by the artifact key generator")

    def make_key(stem, actor):
        return base["ed25519_key"](openssl, key_root / stem, key_root / (stem + "-public.pem"),
                                   environments[actor], root)

    issuer_private, issuer_public, _ = make_key("issuer", "authority")
    requester_private, requester_public, _ = make_key("requester", "requester")
    content_key = key_root / "content.bin"
    credentials["secure_random"](content_key)
    authority = identities["authority"]
    recipients, offer_keys, offers, artifacts = {}, {}, [], []
    for stage, actor in zip(stages, actors[-2:]):
        name, provider, role = actor["id"], actor["identity"], stage["role"]
        home = Path(actor["credential_home"])
        recipient, recipient_public, _ = make_key(name + "-recipient", name)
        offer, offer_public, signer = make_key(name + "-offer", name)
        recipients[provider], offer_keys[signer] = str(recipient_public), str(offer_public)
        mapping = key_root / (name + "-recipient.json")
        write(mapping, {provider: str(recipient)})
        public = home / "public"
        public.mkdir(mode=0o700)
        hint = public / "authority-public.pem"
        shutil.copyfile(issuer_public, hint)
        write(public / "trust-root-registry-v1.json", dict(schemaVersion=1, status="CONFIGURED",
            artifactPolicyAuthority=dict(acceptedModelFamilies=[protected_family], authorityId=authority,
                keyId="gguf-content", protectionEpochs=[EPOCH], publicKeyAlgorithm="ed25519",
                publicKeyPath="public/authority-public.pem", publicKeySha256=digest(hint.read_bytes()),
                signatureAlgorithm="ed25519", grantSchema="ndnsf-di-key-grant-v1")))
        actor["parameters"].update({"grant-authority-public-key": str(hint),
                                    "recipient-key-map": str(mapping),
                                    "selection-offer-key-file": str(offer)})
        cmd = native_command(home, [str(native_prefix / "ndnsf-identity-check"),
                                    "--credential-metadata", str(home), provider])
        key = json.loads(base["run"](cmd, environments[name], root))
        offers.append(dict(provider=provider, service=network["service"], signerKeyId=signer,
                           keyLocatorPrefix=key["keyName"], certificateName=key["certificateName"]))
        backend = backends[role]
        shard_directory = profile.get("stageDirectories", {}).get(
            role, str(scratch / "work" / deployment_id / "gguf-material" / name / role))
        metadata = dict(ggufShardDirectory=str(shard_directory),
                        ggufMaterialIndex=material["index"], ggufRoleIndex=material["inventory"],
                        ggufModelManifestDigest=model_digest, ggufMaterialIndexDigest=pin,
                        ggufBackendAbi=ABIS[backend], ggufCpuLimits=canonical(stage["cpu_limits"]))
        if backend == CUDA_BACKEND:
            metadata["ggufCudaLimits"] = canonical(stage["cuda_limits"])
        artifacts.append(dict(artifact=provider + "/artifacts/gguf/" + role, kind="gguf",
                              backend=backend, role=role, metadata=metadata))

    plan, manifest = root / "service-plan.json", root / "service-manifest.json"
    planner = dict(schemaVersion=2, modelFamily="deepseek-v41", modelFormat="gguf",
                   plannerKind="deepseek-v41-gguf-pp", runtimeBackend=CPU_BACKEND,
                   executionPolicy="DATA_DRIVEN_V2")
    write(plan, dict(version=2, services=[dict(planner, planner=planner, service=network["service"],
            model=model_name, roles=list(ROLES), dependencies=[])]))
    write(manifest, dict(services=[dict(name=network["service"], model=model_name,
                                      roles=list(ROLES), artifacts=artifacts)]))
    options = root / "generation-options.json"
    write(options, dict(useCache=True, outputMode="TOKEN_STREAMING", eosTokenIds=[1],
                        maxNewTokens=3, tokenizerDigest=tokenizer_digest))
    candidate = identity(catalog)
    grant = dict(authority_identity=authority, authority_service=network["artifact_service"],
                 authority_public_key_file=str(issuer_public),
                 requester_private_key_file=str(requester_private), protection_epoch=EPOCH)
    interest_lifetime_ms = profile.get("interest_lifetime_ms", 5000)
    max_event_retries = profile.get("max_event_retries", 8)
    if (not isinstance(interest_lifetime_ms, int) or interest_lifetime_ms < 100 or
            interest_lifetime_ms > 5000):
        raise ValueError("request interest_lifetime_ms is outside the stream contract")
    if (not isinstance(max_event_retries, int) or max_event_retries < 0 or
            max_event_retries > 8):
        raise ValueError("request max_event_retries is outside the stream contract")
    turns, independent = request_turns(root, workload, options, blocks=block_prompt_ids is not None)
    request = dict(service=network["service"], task="task", generation_mode="TOKEN_STREAMING",
                   tokenizer_digest=tokenizer_digest, options_file=str(options), max_candidates=1,
                   max_policy_ms=5000, provider_names=list(placements.values()),
                   timeout_ms=profile["request_timeout_ms"], ack_timeout_ms=5000,
                   no_progress_ms=profile["no_progress_ms"], independent_requests=independent,
                   interest_lifetime_ms=interest_lifetime_ms, max_event_retries=max_event_retries,
                   adapter_composition_digest=identity(adapter), task_descriptor_digest=schema,
                   input_layout_digest=schema, security_policy_digest=digest(policy.read_bytes()))
    requester = dict(schema=REQUESTER_SCHEMA, catalog=catalog, limits=limits, grant=grant,
        model_input=dict(mode="source"), request=request, turns=turns,
        fixed_placement=dict(role_providers=placements),
        offer_admission=dict(candidate_digest=candidate, public_key_files=offer_keys,
            policy=dict(schema="spec180-provider-offer-trust-v1", candidateId=deployment_id,
                        candidateDigest=candidate, trustSchema=namespace + "/trust", entries=offers)))
    authority_config = dict(max_grant_ttl_ms=profile["request_timeout_ms"],
        authority=dict(authority_private_key_file=str(issuer_private),
            requester_public_key_files={identities["requester"]: str(requester_public)},
            content_key_file=str(content_key), content_key_id="gguf-content", protection_epoch=EPOCH,
            recipient_public_key_files=recipients, allowed_model_manifests=[model_digest],
            publication_sources={model_digest: dict(model_name=model_name, model_content_digest=pin,
                canonical_source_digest=pin, artifact_profile_digest=artifact_profile)}))
    config = dict(schema="ndnsf-di-deployment-v1", deployment_id=deployment_id, release=release,
        platform=platform, nodes=nodes, actors=actors, network=network,
        security=dict(controller_certificate=certificates["controller"], trust_schema=str(trust),
                      controller_policy=str(policy)),
        storage={**{name + "_root": str(root / name) for name in ("state", "evidence", "repo")},
                 "scratch_root": str(scratch / "work"), "cache_root": str(scratch / "cache"),
                 "max_bytes": profile["storage_budget_bytes"]},
        model=dict(plan=str(plan), manifest=str(manifest), tokenizer=str(tokenizer)),
        requester=requester, artifact_authority=authority_config)
    config_path = root / "deployment.json"
    write(config_path, config)
    preflight = root / "material-preflight.json"
    write(preflight, dict(schema=REQUESTER_SCHEMA, catalog=catalog, limits=limits))
    home = Path(actors[2]["credential_home"])
    cmd = native_command(home, [str(native_prefix / "ndnsf-di-gguf-index"),
                               "--pipeline-material", str(preflight)],
                         (preflight, material["index"], material["inventory"], material["metadata"]))
    summary = json.loads(base["run"](cmd, environments["requester"], root))
    if summary["materialIndexDigest"] != pin or summary["modelManifestDigest"] != model_digest or (
            [(row["role"], row["layerBegin"], row["layerEnd"]) for row in summary["roles"]] !=
            [(ROLES[0], 0, profile["cut"]), (ROLES[1], profile["cut"], profile["layer_count"])]):
        raise ValueError("native stage plan differs from the GGUF deployment profile")
    write(root / "stage-plan.json", summary)
    write(root / "oracle-policy.json", dict(profile["oracle"],
        schema="ndnsf-di-gguf-pp-oracle-v1", modelDigest=model_digest,
        sourceRevision=profile["source_revision"], tokenizerDigest=tokenizer_digest,
        context=stages[0]["cpu_limits"]["context_tokens"], layerCount=profile["layer_count"],
        cut=profile["cut"], promptTokens=prompt_ids, eosToken=1,
        minNewTokens=3, maxNewTokens=3,
        participants=[dict(provider=placements[row["role"]], artifactDigest=row["artifactDigest"])
                      for row in summary["roles"]]))
    write(root / "cluster-check.json",
          json.loads(base["run"]([operator, "cluster", "check", "--config", config_path],
                                os.environ, root, seconds=600)))
    return config_path


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--profile", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--operator", type=Path, required=True)
    args = parser.parse_args()
    os.umask(0o077)
    print(render(read(args.profile), args.output.absolute(), args.operator.resolve(strict=True)))
