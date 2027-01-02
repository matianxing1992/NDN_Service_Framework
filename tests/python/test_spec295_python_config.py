"""Spec 295 Python configuration: prepare scripts accept the adaptive splitter."""

import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
from unittest.mock import patch

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "Experiments"))


def _load(name, relative):
    spec = importlib.util.spec_from_file_location(name, ROOT / relative)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


prepare = _load("spec295_native_deployment_preparation",
                "Experiments/prepare-native-deployment.py")
profile_script = _load("spec295_qwen_placement_profile",
                       "Experiments/prepare-qwen-placement-profile.py")


def _artifact(root, name, payload):
    (root / name).write_bytes(payload)
    return dict(path=name, bytes=len(payload),
                sha256=hashlib.sha256(payload).hexdigest())


ADAPTIVE_LAYER_PROFILE = {
    "layers": 28, "hidden": 1024, "vocab": 151936,
    "weight_bytes": 985894912, "embedding_bytes": 200000000,
    "kv_bytes_per_token": 131072, "activation_bytes": 536870912,
    "workspace_bytes": 536870912, "transient_bytes": 536870912,
}


def _whole_model_catalog(adaptive=True):
    from qwen_catalog_layout import SCHEMA, planning_graph_digest

    identity = planning_graph_digest("Qwen/Qwen3-0.6B", "frozen", "float32", [[0, 28]])
    splitter = {
        "kind": "QWEN", "roles": ["/LLM/Pipeline/Stage/0"],
        "layer_ranges": [[0, 28]], "tensor_degrees": [1],
        "artifact_digests_by_role": {"/LLM/Pipeline/Stage/0": "sha256:" + "e" * 64},
        "weight_bytes_by_role": {"/LLM/Pipeline/Stage/0": 1073741824},
        "resources_by_role": {"/LLM/Pipeline/Stage/0": {
            "backends": ["onnxruntime"], "weight_bytes": 1073741824,
            "workspace_bytes": 1073741824, "activation_bytes": 536870912,
            "kv_bytes": 134217728, "transient_bytes": 536870912,
            "safety_margin": 1.1}},
        "input_ingress_role": "/LLM/Pipeline/Stage/0",
        "result_egress_role": "/LLM/Pipeline/Stage/0",
    }
    if adaptive:
        splitter["adaptive"] = True
        splitter["layer_resource_profile"] = dict(ADAPTIVE_LAYER_PROFILE)
    return dict(
        schema=SCHEMA,
        model=dict(model_name="Qwen/Qwen3-0.6B", source_revision="frozen",
                   precision="float32", quantization_subtype="weight_only_int4",
                   graph_digest=identity, content_digest="sha256:" + "c" * 64),
        node_mapping={"layer-%02d" % index: [index] for index in range(28)},
        recipe=dict(max_source_bytes=985894912, max_assembled_bytes=3392676128,
                    max_nodes=10000, artifact_profile_digest="sha256:" + "d" * 64,
                    assembler_descriptor_digest="sha256:" + "f" * 64,
                    backend_abi="onnxruntime-cpu-v1", precision="float32",
                    quantization="weight_only_int4", layout="native",
                    padding="none", protection_epoch="epoch-1"),
        splitter=splitter)


def _grouped_catalog():
    from qwen_catalog_layout import SCHEMA, planning_graph_digest

    identity = planning_graph_digest("Qwen/Qwen3-0.6B", "frozen", "float32", [[0, 28]])
    base = "/LLM/Pipeline/Stage/0"
    layout = dict(
        roles=[base, "/LLM/Pipeline/Stage/1"],
        layer_ranges=[[0, 14], [14, 28]], tensor_degrees=[1, 1],
        artifact_digests_by_role={base: "sha256:" + "e" * 64,
                                  "/LLM/Pipeline/Stage/1": "sha256:" + "e" * 64},
        weight_bytes_by_role={base: 1073741824, "/LLM/Pipeline/Stage/1": 1073741824},
        resources_by_role={base: {"backends": ["onnxruntime"], "weight_bytes": 1073741824,
                                  "workspace_bytes": 1073741824, "activation_bytes": 536870912,
                                  "kv_bytes": 134217728, "transient_bytes": 536870912,
                                  "safety_margin": 1.1}},
        input_ingress_role=base, result_egress_role="/LLM/Pipeline/Stage/1")
    return dict(
        schema=SCHEMA,
        model=dict(model_name="Qwen/Qwen3-0.6B", source_revision="frozen",
                   precision="float32", quantization_subtype="weight_only_int4",
                   graph_digest=identity, content_digest="sha256:" + "c" * 64),
        node_mapping={"layer-%02d" % index: [index] for index in range(28)},
        recipe=dict(max_source_bytes=985894912, max_assembled_bytes=3392676128,
                    max_nodes=10000, artifact_profile_digest="sha256:" + "d" * 64),
        splitter=dict(kind="QWEN", layouts=[layout, layout]))


def _local_profile(root, *, adaptive=True, score="request-cost-v2", calibration=True,
                   **overrides):
    recipe = dict(
        assetId="qwen3-0.6b-int4-frozen-export", recipeVersion=1,
        repository="Qwen/Qwen3-0.6B", revision="frozen", license="test-only",
        toolVersions={"onnx": "test"}, transforms=[], modelContract={},
        files=dict(canonicalGraph=dict(path="graph.onnx", bytes=1, sha256="0" * 64),
                   canonicalWeights=dict(path="weights.bin", bytes=1, sha256="1" * 64),
                   tokenizer=dict(path="tokenizer.json", bytes=1, sha256="2" * 64)))
    catalog = _whole_model_catalog(adaptive) if adaptive else _grouped_catalog()
    options = dict(maxNewTokens=4, outputMode="TOKEN_STREAMING", useCache=True,
                   sampling={"mode": "Greedy"})
    topology = ("[nodes]\nrequester: _\nprovider0: _\nprovider1: _\nrouter: _\n"
                "[links]\nrequester:router delay=1ms bw=1000 loss=0\n"
                "provider0:router delay=1ms bw=1000 loss=0\n"
                "provider1:router delay=1ms bw=1000 loss=0\n")
    profile = dict(
        schema="ndnsf-experiment-local-profile-v1", id="qwen-adaptive-test",
        assetRecipe=_artifact(root, "asset-recipe.json", json.dumps(recipe).encode()),
        catalog=_artifact(root, "catalog.json", json.dumps(catalog).encode()),
        generationOptions=_artifact(root, "generation-options.json",
                                    json.dumps(options).encode()),
        model=dict(name="Qwen/Qwen3-0.6B", family="qwen",
                   repository="Qwen/Qwen3-0.6B", revision="frozen",
                   precision="float32", quantization="weight_only_int4"),
        budgets=dict(maxPreparedBytes=1 << 30, conversationRetentionMs=600000,
                     requestTimeoutMs=300000, permissionWaitMs=30000, noProgressMs=30000,
                     publicationMarginBytes=1 << 20, storageBytes=1 << 30,
                     bootstrapMs=60000, largeDataImsLimit=64),
        requestIdentities={field: "sha256:" + "a" * 64 for field in
                           ("taskDescriptor", "adapterComposition", "inputLayout")},
        canonicalGraphIdentity=_whole_model_catalog(adaptive)["model"]["graph_digest"],
        placementMode="dynamic", requireResourceEvidence=True,
        placementScoreMode=score,
        fixture=dict(turns=[
            dict(input_tokens=[0, 3, 7], generation=dict(generationId="1" * 32)),
            dict(input_tokens=[0, 3, 7], generation=dict(generationId="2" * 32))]),
        platform=dict(kind="minindn",
                      topology=_artifact(root, "topology.conf", topology.encode())),
        providers=[
            dict(node="provider0", gpu_devices=[], resources={
                "cpus": 1, "limit-memory-mib": 2048, "limit-disk-mib": 4096,
                "limit-nic-mbps": 1000, "disk-media": "ssd"}),
            dict(node="provider1", gpu_devices=[], resources={
                "cpus": 2, "limit-memory-mib": 2048, "limit-disk-mib": 4096,
                "limit-nic-mbps": 1000, "disk-media": "ssd"})],
        nodes=[dict(id=name, host=name, cpus=8, gpu_devices=[])
               for name in ("requester", "provider0", "provider1", "router")])
    if adaptive:
        profile["adaptive"] = True
    if calibration:
        profile["placementCalibration"] = _artifact(
            root, "calibration.json",
            json.dumps({"schema": "ndnsf-di-cpu-calibration-v2"}).encode())
    profile.update(overrides)
    path = root / "profile.json"
    path.write_text(json.dumps(profile))
    return path


def test_adaptive_profile_loads_request_cost_v2_with_bounded_search():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root, expectedTurns=5, maxCandidates=8,
                              maxPolicyMs=1500)
        *_, projection = prepare.load_local_profile(path)
        options = projection["placement_options"]
        assert options["placement_score_mode"] == "request-cost-v2"
        assert options["expected_turns"] == 5
        assert options["max_policy_ms"] == 1500
        assert options["max_candidates"] == 8
        assert options["placement_strategy"] == "native-observation-aware-v4"


def test_sampling_history_uses_failed_draws_and_checks_environment():
    collection = _load("spec295_collection", "Experiments/spec295_collection.py")
    sampling = dict(mode="RANDOM_FEASIBLE", seed_hex="a" * 16, frozen_only=False,
                    primary_cap=2, pair_caps={"change_split": 1, "change_placement": 1})
    row = dict(schema="spec295-r14-design-v7", id="env", group="group", split="train",
               sampling=sampling)
    initial = dict(cache="K2", input="toy")
    cold = collection.sampling_request(row, initial, [])
    failed = dict(environment="env", group="group", split="train", purpose="primary",
                  error="expired", receipt=dict(cold, pool_digest="pool", replay=False,
                                                action=["Single"]))
    with pytest.raises(ValueError, match="NETWORK_DIGEST"):
        collection.sampling_request(row, initial, [dict(failed, scope="field")])
    with pytest.raises(ValueError, match="CONTROL_HISTORY"):
        collection.sampling_request(row, initial, [dict(failed, purpose="control")])
    following = collection.sampling_request(row, initial, [failed])
    assert following["draw"] == 1 and following["history"] == [["Single"]]
    with pytest.raises(ValueError, match="INITIAL_DRIFT"):
        collection.sampling_request(row, dict(initial, cache="K0"), [failed])
    with pytest.raises(ValueError, match="PRIMARY_CAP"):
        collection.sampling_request(row, initial, [failed, dict(failed, receipt=None)])
    with pytest.raises(ValueError, match="DESIGN"):
        collection.sampling_request(dict(row, split="test"), initial, [])


def test_sampling_one_supplement_can_close_both_contrasts():
    collection = _load("spec295_collection", "Experiments/spec295_collection.py")
    row = dict(schema="spec295-r14-design-v7", id="env", group="g", split="train",
               sampling=dict(mode="RANDOM_FEASIBLE", seed_hex="a" * 16, frozen_only=False,
                             primary_cap=2, pair_caps={"change_split": 1, "change_placement": 1}))
    initial = dict(cache="K2")
    options = collection.sampling_request(row, initial, [])

    def record(cut, order, purpose="primary"):
        receipt = dict(options, pool_digest="pool", replay=False,
                       action=["PP", [1, 1], cut, order], purpose=purpose)
        return dict(environment="env", group="g", split="train", purpose=purpose,
                    failure="TIMEOUT", receipt=receipt)

    primary = [record(14, "AB"), record(15, "BA")]
    request = collection.sampling_request(row, initial, primary, purpose="change_split")
    assert request["draw"] == 2
    with pytest.raises(ValueError, match="PAIR_ALREADY_PRESENT"):
        collection.sampling_request(row, initial, primary + [record(15, "AB", "change_split")],
                                    purpose="change_placement")
    request = collection.sampling_request(row, initial, primary + [record(16, "AB", "change_split")],
                                          purpose="change_placement")
    assert request["history"] == [r["receipt"]["action"] for r in primary]


def test_sampling_keeps_zero_ack_and_post_draw_timeout():
    collection = _load("spec295_collection", "Experiments/spec295_collection.py")
    config = dict(environment="env", group="g", initial_digest="initial", split="train",
                  seed_hex="a" * 16, purpose="primary", draw=0, batch=0, check_budget=64)
    missing = collection.attempt_record(config, "", attempt_id="a", failure="NO_ACK")
    assert missing["receipt"] is None and not missing["turns"]
    receipt = dict(config, action=["PP"], replay=False)
    log = "NDNSF_DI_SAMPLING_DRAW requestId=req snapshot=digest receiptJson=" + json.dumps(receipt)
    timeout = collection.attempt_record(config, log, attempt_id="b", parent="a",
                                        failure="TIMEOUT", censored=True)
    assert timeout["receipt"] == receipt and timeout["censored"] and timeout["parent"] == "a"
    assert not timeout["turns"] and "elapsed_ms" not in timeout
    with pytest.raises(ValueError, match="MULTIPLE_DRAWS"):
        collection.attempt_record(config, log + "\n" + log, attempt_id="bad", failure="TIMEOUT")


def test_sampling_checks_role_order_snapshot_boot_and_release():
    collection = _load("spec295_collection", "Experiments/spec295_collection.py")
    options = dict(environment="example", group="group", split="val", version=1,
                   history=[], seed_hex="a" * 16, order_seed_hex="b" * 16, purpose="primary",
                   initial_digest="init", batch=0, check_budget=2, draw=0)
    action = ["PP", [1, 1], [[1, 3], [[], []]],
              [["/b", "onnxruntime-cpu", "cpu"], ["/a", "onnxruntime-cpu", "cpu"]]]
    receipt = dict(options, action=action, replay=False, branch_counts=[1, 1, 1, 2],
                   probability=[1, 2], checked=2, unique=2, rejected=0, incompatible=0,
                   duplicates=0, providers=2)
    snapshot = json.dumps(dict(request_id="r", provider_roster=["/a", "/b"],
                               provider_offers=[dict(provider=p, boot_epoch=1)
                                                for p in ("/a", "/b")]))
    digest = "sha256:" + hashlib.sha256(snapshot.encode()).hexdigest()
    roles = json.dumps({"A": "/b", "B": "/a"})
    log = "\n".join([
        f"NDNSF_DI_SAMPLING_INPUT requestId=r snapshot={digest} snapshotJson={snapshot}",
        f"NDNSF_DI_SAMPLING_DRAW requestId=r snapshot={digest} receiptJson={json.dumps(receipt)}",
        f'NDNSF_DI_SAMPLING_BOUND requestId=r candidate=id order=["A","B"] roles={roles}',
        "NDNSF_DI_NATIVE_PLACEMENT_SELECTED requestId=r strategy=native-fixed-provider-map "
        f"providerByRoleJson={roles}",
        "x role=user event=SELECTION_PUBLISHED steady_us=99 requestId=probe service=y",
        "x role=user event=SELECTION_PUBLISHED steady_us=100 requestId=r service=y",
        "x executionRole=requester phase=terminal steady_us=1100 requestId=r service=y"])
    request = dict(requestId="r", status="executed", leaseDrainConfirmed=True,
                   responseStatus=True, error="", elapsedMs=2, planDigest="plan")
    providers = []
    for role, provider in json.loads(roles).items():
        final = dict(providerBootId="1", roles=[role], providerName=provider,
                     requestId="r", realCompute="true", executionCompleted="true",
                     runnerKind="onnxruntime-cpu", cpuFallbackUsed="false")
        providers.append(dict(provider=provider, role=role, planDigest="plan",
                              requestId="r", providerBootId="1", finalExecutionEvidence=final,
                              completionAdmitted=True, failureReason="", epochsExecuted=1))
    outcome = collection.verify_turn(log, request, providers, options)
    assert outcome["selection_to_terminal_ms"] == 1
    children = [dict(r, epochsExecuted=0, hasEpochStatistics=False, attemptEpoch=1,
                     sealedComputeEntries=["part"], finalExecutionEvidence=dict(
                         r["finalExecutionEvidence"], attemptEpoch="1", planDigest="plan",
                         loadCompleted="true", exactForwardCacheHit="false")) for r in providers]
    with pytest.raises(ValueError, match="EXECUTION"):
        collection.verify_turn(log, request, children, options)
    assert collection.verify_turn(log, request, children, options, stateless=True) == outcome
    children[0]["finalExecutionEvidence"]["attemptEpoch"] = "2"
    with pytest.raises(ValueError, match="EXECUTION"):
        collection.verify_turn(log, request, children, options, stateless=True)
    control = dict(options, purpose="control", mode="FIXED_CONTROL", split="control",
                   control_action=action)
    pinned = dict(receipt, purpose="control", split="control")
    for key in ("probability", "branch_counts"):
        pinned.pop(key)
    fixed_log = log.replace(json.dumps(receipt), json.dumps(pinned))
    assert collection.verify_turn(fixed_log, request, providers, control)["receipt"] == pinned
    with pytest.raises(ValueError, match="CONTROL"):
        collection.verify_turn(fixed_log, request, providers, dict(control, control_action=[]))
    with pytest.raises(ValueError, match="ROLE_ORDER"):
        collection.verify_turn(log.replace('order=["A","B"]', 'order=["B","A"]'),
                               request, providers, options)
    with pytest.raises(ValueError, match="SNAPSHOT"):
        collection.verify_turn(log.replace(digest, "different"), request, providers, options)
    providers[0]["providerBootId"] = "2"
    with pytest.raises(ValueError, match="RESTART"):
        collection.verify_turn(log, request, providers, options)
    hold = "x event=EXCLUSIVE_ACK_OFFERED steady_us=10 requestId=r x=y\n"
    release = "x event=EXCLUSIVE_ACK_NOT_SELECTED steady_us=1010 requestId=r x=y"
    assert collection.check_releases({"/a": hold + release}, "r", {})[
        "/a"]["offer_to_decision_ms"] == 1
    with pytest.raises(ValueError, match="DECISION_MISSING"):
        collection.check_releases({"/a": hold}, "r", {})


def test_sampling_profile_preserves_random_collection_and_rejects_legacy_menu(tmp_path):
    sampling = {"mode": "RANDOM_FEASIBLE", "seed_hex": "1111222233334444"}
    path = _local_profile(tmp_path, sampling=sampling)
    *_, projection = prepare.load_local_profile(path)
    assert projection["placement_options"]["sampling"] == sampling
    control = dict(sampling, mode="FIXED_CONTROL", split="control", purpose="control",
                   control_action=["Single", [1], [[3], [[]]], [["/a", "onnxruntime-cpu", "cpu"]]])
    *_, projection = prepare.load_local_profile(_local_profile(tmp_path, sampling=control))
    assert projection["placement_options"]["sampling"] == control
    path = _local_profile(tmp_path, sampling=sampling, candidates=["Single"])
    with pytest.raises(ValueError, match="SAMPLING_INVALID"):
        prepare.load_local_profile(path)


def test_adaptive_profile_defaults_to_eight_candidates_and_2000ms():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        *_, projection = prepare.load_local_profile(_local_profile(root))
        options = projection["placement_options"]
        assert options["max_candidates"] == 8
        assert options["max_policy_ms"] == 2000
        assert "expected_turns" not in options


def test_legacy_profile_keeps_candidate_and_policy_defaults():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root, adaptive=False,
                              score="preparation-and-network", calibration=False)
        *_, projection = prepare.load_local_profile(path)
        options = projection["placement_options"]
        assert options["max_candidates"] == 2
        assert "max_policy_ms" not in options


@pytest.mark.parametrize("change, message", [
    ({"expectedTurns": 0}, "EXPECTED_TURNS_INVALID"),
    ({"expectedTurns": True}, "EXPECTED_TURNS_INVALID"),
    ({"expectedTurns": "5"}, "EXPECTED_TURNS_INVALID"),
    ({"maxPolicyMs": 0}, "MAX_POLICY_INVALID"),
    ({"maxPolicyMs": 2001}, "MAX_POLICY_INVALID"),
    ({"maxPolicyMs": True}, "MAX_POLICY_INVALID"),
    ({"maxCandidates": 1}, "MAX_CANDIDATES_INVALID"),
    ({"maxCandidates": 17}, "MAX_CANDIDATES_INVALID"),
    ({"maxCandidates": True}, "MAX_CANDIDATES_INVALID"),
])
def test_adaptive_profile_rejects_invalid_bounds(change, message):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root, **change)
        with pytest.raises(ValueError, match=message):
            prepare.load_local_profile(path)


def test_adaptive_profile_rejects_non_boolean_flag():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root)
        profile = json.loads(path.read_text())
        profile["adaptive"] = "true"
        path.write_text(json.dumps(profile))
        with pytest.raises(ValueError, match="ADAPTIVE_INVALID"):
            prepare.load_local_profile(path)


def test_local_request_cost_v2_requires_calibration():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root, adaptive=False, calibration=False,
                              placementScoreMode="request-cost-v2")
        with pytest.raises(ValueError, match="CALIBRATION_REQUIRED"):
            prepare.load_local_profile(path)


def test_pipeline_calibration_matches_native_range_contract():
    import calibrate_qwen06b_cpu as calibration

    path = ROOT / "Experiments/fixtures/spec295-dataset/calibration-qwen36-27b-v2.json"
    doc = calibration.load_and_validate(path)
    row, = doc["rows"]
    row["pipeline_cold_ms"] = [[0, 21, 251420.392], [21, 64, 251469.506]]
    assert calibration.validate_calibration(doc) == []
    row["degree"] = 2
    with pytest.raises(calibration.CalibrationError):
        calibration.validate_calibration(doc)
    row["degree"] = 1
    for invalid in ([], [[0, 64, 7]], [[21, 65, 7]], [[2, 2, 7]], [[1, 2, 0]],
                    [[0, 21, 9], [0, 21, 10]], [[0, 21, float("nan")]], [[True, 2, 1]]):
        row["pipeline_cold_ms"] = invalid
        with pytest.raises(calibration.CalibrationError):
            calibration.validate_calibration(doc)


def test_legacy_policy_bound_stays_bounded_at_60s():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root, adaptive=False,
                              score="preparation-and-network", calibration=False,
                              maxPolicyMs=60000, maxCandidates=4)
        *_, projection = prepare.load_local_profile(path)
        assert projection["placement_options"]["max_policy_ms"] == 60000
        assert projection["placement_options"]["max_candidates"] == 4
        path = _local_profile(root, adaptive=False,
                              score="preparation-and-network", calibration=False,
                              maxPolicyMs=60001)
        with pytest.raises(ValueError, match="MAX_POLICY_INVALID"):
            prepare.load_local_profile(path)


@pytest.mark.parametrize("change, message", [
    ({"grouped": True}, "whole-model Qwen catalog"),
    ({"drop_profile": True}, "requires layer_resource_profile"),
])
def test_adaptive_profile_requires_whole_model_layer_profile(change, message):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root, adaptive=True)
        profile = json.loads(path.read_text())
        catalog = json.loads((root / "catalog.json").read_text())
        if change.get("drop_profile"):
            catalog["splitter"].pop("layer_resource_profile")
        else:
            # A grouped layout set is not an adaptive whole-model catalog.
            catalog["splitter"] = _grouped_catalog()["splitter"]
            catalog["splitter"]["adaptive"] = True
            catalog["splitter"]["layer_resource_profile"] = dict(ADAPTIVE_LAYER_PROFILE)
        profile["catalog"] = _artifact(root, "catalog.json",
                                       json.dumps(catalog).encode())
        path.write_text(json.dumps(profile))
        with pytest.raises(ValueError, match=message):
            prepare.load_local_profile(path)


def test_adaptive_profile_requires_dynamic_placement():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root, adaptive=True)
        profile = json.loads(path.read_text())
        profile["placementMode"] = "fixed"
        path.write_text(json.dumps(profile))
        with pytest.raises(ValueError, match="ADAPTIVE_INVALID: requires dynamic placement"):
            prepare.load_local_profile(path)


def test_queue_wait_bound_budget_is_validated():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        path = _local_profile(root)
        profile = json.loads(path.read_text())
        profile["budgets"]["queueWaitBoundMsPerItem"] = -1
        path.write_text(json.dumps(profile))
        with pytest.raises(ValueError, match="BUDGET_INVALID: queueWaitBoundMsPerItem"):
            prepare.load_local_profile(path)
        profile["budgets"]["queueWaitBoundMsPerItem"] = 0
        path.write_text(json.dumps(profile))
        *_, projection = prepare.load_local_profile(path)
        assert projection["provider_resources"]["provider-0"]["cpus"] == 1


def _fake_placement_prefix(root, *, tensor=False):
    """Copy the real profile resources into a private fake installed prefix."""
    resources = root / "prefix/share/ndnsf/Experiments"
    for relative in ("profiles/qwen06b-tp-cpu.json", "profiles/qwen06b-pp-cpu.json",
                     "recipes/qwen3-0.6b-int4.json",
                     "fixtures/native-deployment/qwen06b-full-catalog.json",
                     "fixtures/native-deployment/qwen06b-generation-options.json"):
        target = resources / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((ROOT / "Experiments" / relative).read_bytes())
    (root / "prefix/bin").mkdir(parents=True)
    return root / "prefix"


def _fake_tokenizer_output(text, digest, tokens=24):
    return json.dumps({"tokenIds": [1] * tokens, "decodedText": text,
                       "addSpecialTokens": False, "tensorBundleHex": "",
                       "tokenizerDigest": digest}).encode()


def _run_freeze(tmp_path, argv, *, tokens=24):
    prefix = _fake_placement_prefix(tmp_path)
    output = tmp_path / "profile-out"
    manifest = tmp_path / "asset-manifest.json"
    manifest.write_text("{}")
    tokenizer = tmp_path / "tokenizer.json"
    tokenizer.write_text("{}")
    captured = {}

    def check_output(command, **kwargs):
        binary = Path(command[0]).name
        if binary == "DI_NativeRequester":
            request = json.loads(Path(command[-1]).read_text())
            from qwen_catalog_layout import derive_catalog
            spec = request["layouts"][0]
            if max(spec["tensor_degrees"]) > 1:
                layout = {"kind": "tp", "degree": spec["tensor_degrees"][0]}
            else:
                end, ranges = 0, []
                for count in spec["layer_counts"]:
                    ranges.append([end, end + count])
                    end += count
                layout = {"kind": "pipeline", "layer_ranges": ranges}
            captured["domain"] = request
            return json.dumps(derive_catalog(request["catalog"], layout)).encode()
        if binary == "ndnsf-di-tokenize-input":
            text = Path(command[command.index("--text-file") + 1]).read_text()
            digest = command[command.index("--tokenizer-digest") + 1]
            captured["text"] = text
            return _fake_tokenizer_output(text, digest, tokens)
        raise AssertionError("unexpected command: " + repr(command))

    with patch.object(profile_script, "validate_manifest",
                      return_value={"tokenizer": tokenizer}), \
            patch.object(profile_script.subprocess, "check_output", check_output):
        profile_script.freeze(_args(prefix, output, manifest, argv))
    return json.loads((output / "profile.json").read_text()), output, captured


def _args(prefix, output, manifest, argv):
    # Mirror the script's CLI defaults without invoking its argparse block,
    # which calls freeze() on parse.
    options = dict(
        asset_manifest=manifest, prefix=prefix, output=output, providers=2,
        memory_mib=2048, first_memory_mib=None, input_tokens=24, output_tokens=2,
        layout=None, fixed=None, rates=None, swap=False, refresh="off", score=None,
        adaptive=False, layer_resource_profile=None, expected_turns=None,
        max_policy_ms=None, max_candidates=None, queue_wait_bound_ms_per_item=None,
        provider_lease_ms=None, calibration=None, advisor="off", weights=None,
        apply_weights=False, star_topology=False, link_bandwidth=1000,
        link_delay="1ms", link_loss="0", max_assembled_bytes=None)
    options.update(argv)
    return profile_script.argparse.Namespace(**options)


def _write_calibration(tmp_path):
    path = tmp_path / "calibration.json"
    path.write_text(json.dumps({"schema": "ndnsf-di-cpu-calibration-v2"}))
    return path


def test_adaptive_profile_catalog_keeps_whole_model_layout_and_ceiling(tmp_path):
    layer = tmp_path / "layer-profile.json"
    layer.write_text(json.dumps(ADAPTIVE_LAYER_PROFILE))
    profile, output, captured = _run_freeze(tmp_path, {
        "adaptive": True, "layer_resource_profile": layer,
        "calibration": _write_calibration(tmp_path), "expected_turns": 5,
        "queue_wait_bound_ms_per_item": 25, "star_topology": True})
    catalog = json.loads((output / "catalog.json").read_text())
    assert catalog["splitter"]["adaptive"] is True
    assert catalog["splitter"]["layer_resource_profile"] == ADAPTIVE_LAYER_PROFILE
    assert "layouts" not in catalog["splitter"]
    assert catalog["splitter"]["roles"] == ["/LLM/Pipeline/Stage/0"]
    assert catalog["splitter"]["layer_ranges"] == [[0, 28]]
    assert catalog["recipe"]["max_assembled_bytes"] == 3392676128
    assert profile["adaptive"] is True
    assert profile["placementScoreMode"] == "request-cost-v2"
    assert profile["maxPolicyMs"] == 2000
    assert profile["maxCandidates"] == 8
    assert profile["expectedTurns"] == 5
    assert profile["budgets"]["queueWaitBoundMsPerItem"] == 25
    assert profile["placementCalibration"]["path"] == "calibration.json"
    assert profile["providers"] and all(p["node"].startswith("provider") for p in profile["providers"])
    assert "requester" in profile["platform"]["actor_nodes"]
    # Star topology: every leaf links to the router.
    topology = (output / "topology.conf").read_text()
    assert "requester:router" in topology and "provider0:router" in topology
    assert "provider1:router" in topology


def test_adaptive_profile_accepts_single_base_layout_and_rejects_many(tmp_path):
    layer = tmp_path / "layer-profile.json"
    layer.write_text(json.dumps(ADAPTIVE_LAYER_PROFILE))
    profile, output, _ = _run_freeze(tmp_path, {
        "adaptive": True, "layer_resource_profile": layer, "layout": ["pp14"],
        "calibration": _write_calibration(tmp_path)})
    catalog = json.loads((output / "catalog.json").read_text())
    assert "layouts" not in catalog["splitter"]
    assert catalog["splitter"]["adaptive"] is True
    with pytest.raises(ValueError, match="at most one base layout"):
        _run_freeze(tmp_path / "bad", {
            "adaptive": True, "layer_resource_profile": layer,
            "layout": ["pp14", "pp12"], "calibration": _write_calibration(tmp_path)})


def test_adaptive_profile_requires_layer_profile_and_calibration(tmp_path):
    with pytest.raises(ValueError, match="requires --layer-resource-profile"):
        _run_freeze(tmp_path / "a", {"adaptive": True,
                                     "calibration": _write_calibration(tmp_path)})
    layer = tmp_path / "layer-profile.json"
    layer.write_text(json.dumps(ADAPTIVE_LAYER_PROFILE))
    with pytest.raises(ValueError, match="request-cost-v2 requires a calibration"):
        _run_freeze(tmp_path / "b", {"adaptive": True, "layer_resource_profile": layer})
    with pytest.raises(ValueError, match="request-cost-v2 requires a calibration"):
        _run_freeze(tmp_path / "c", {"layout": ["pp14"], "score": "request-cost-v2"})


def test_legacy_non_tensor_keeps_1088_mib_and_tensor_keeps_twice_source(tmp_path):
    profile, output, _ = _run_freeze(tmp_path / "pp", {"layout": ["pp14"]})
    catalog = json.loads((output / "catalog.json").read_text())
    assert catalog["recipe"]["max_assembled_bytes"] == 1088 * (1 << 20)
    assert "adaptive" not in catalog["splitter"]
    assert profile["placementScoreMode"] == "preparation-and-network"
    assert "maxPolicyMs" not in profile
    profile, output, _ = _run_freeze(tmp_path / "tp", {"layout": ["tp"]})
    catalog = json.loads((output / "catalog.json").read_text())
    assert catalog["recipe"]["max_assembled_bytes"] == 2 * catalog["recipe"]["max_source_bytes"]


def test_explicit_max_assembled_bytes_wins_for_adaptive(tmp_path):
    layer = tmp_path / "layer-profile.json"
    layer.write_text(json.dumps(ADAPTIVE_LAYER_PROFILE))
    _, output, _ = _run_freeze(tmp_path, {
        "adaptive": True, "layer_resource_profile": layer,
        "calibration": _write_calibration(tmp_path),
        "max_assembled_bytes": 1140850688})
    catalog = json.loads((output / "catalog.json").read_text())
    assert catalog["recipe"]["max_assembled_bytes"] == 1140850688


def test_star_topology_supports_three_and_four_providers(tmp_path):
    for count in (3, 4):
        profile, output, _ = _run_freeze(tmp_path / str(count), {
            "star_topology": True, "providers": count, "layout": ["pp14"]})
        topology = (output / "topology.conf").read_text()
        assert "router: _" in topology
        for index in range(count):
            assert f"provider{index}:router" in topology
        assert [row["node"] for row in profile["providers"]] == [
            f"provider{index}" for index in range(count)]
        assert "requester:router" in topology


def test_request_cost_v2_requires_calibration(tmp_path):
    with pytest.raises(ValueError, match="request-cost-v2 requires a calibration"):
        _run_freeze(tmp_path, {"layout": ["pp14"], "score": "request-cost-v2"})


def test_advisor_accepts_request_cost_v2_with_calibration(tmp_path):
    profile, _, _ = _run_freeze(tmp_path, {
        "layout": ["pp14", "pp12"], "score": "request-cost-v2",
        "advisor": "shadow", "calibration": _write_calibration(tmp_path)})
    assert profile["placementAdvisor"] == "shadow"
    assert profile["placementScoreMode"] == "request-cost-v2"


def test_capacity_study_pairs_and_disjoint_holdout(tmp_path):
    import generate_qwen06b_spec295_dataset as generator
    import run_qwen06b_spec295_suite as suite

    generator.generate_capacity_study(tmp_path, generator.DEFAULT_SEED)
    rows = [json.loads(line) for line in (tmp_path / "capacity.jsonl").read_text().splitlines()]
    assert len(rows) == 2000
    assert len({row["scenario_id"] for row in rows}) == len(rows)
    assert sum(row["split"] == "heldout_test" for row in rows) == 400
    for left, right in zip(rows[::2], rows[1::2]):
        assert left["split"] == right["split"]
        assert left["workload"] == right["workload"]
        assert left["scenario_id"][:-1] == right["scenario_id"][:-1]
        assert left["resources"] != right["resources"] or left["network"] != right["network"]
    manifest = suite.load_manifest(tmp_path / "capacity-minindn.json")
    only, = suite.expand_runs(manifest, scenario_id="only1")
    assert only["layout"] == "adaptive-joint"
    runs = suite.expand_runs(manifest, scenario_id="split41")
    assert {run["layout"] for run in runs} == {"adaptive-joint", "single", "pp-equal", "pp-offset"}


def test_regret_requires_matched_inputs_and_distinct_physical_plans():
    import analyze_qwen06b_spec295 as analysis

    manifest = {"scenarios": [{"scenario_id": "case"}]}
    a = dict(scenario_id="case", suite="S1", run_id="a", strategy="spec295-joint",
             status="COMPLETE", cost_ms=100, oracle_pass=True, input_digest="input",
             cleanup_ok=True, assertions_ok=True,
             physical_layouts=[[["provider-0", "stage", 0, 64, 0]]])
    b = dict(a, strategy="single", run_id="b", cost_ms=90,
             physical_layouts=[[["provider-0", "fixed", 0, 64, 0]]])
    costs = lambda rows: analysis.aggregate_tier_b(rows, manifest)["scenario_costs"]
    assert not costs([a])
    assert not costs([a, b])
    b["physical_layouts"][0][0][0] = "provider-1"
    assert costs([a, b])["case"]["single"] == 90
    assert not costs([a, dict(b, input_digest="other")])
    assert not costs([a, dict(b, oracle_pass=False)])
    assert not costs([a, dict(b, cleanup_ok=False)])
    assert not costs([a, dict(b, assertions_ok=False)])
    assert not costs([a, dict(b, workload={"generated_tokens": 8})])
    assert not costs([a, dict(b, link={"delay_us": 500})])
    assert not costs([a, dict(b, physical_layouts=None)])
    assert analysis._spearman([(1, 4), (1, 4), (2, 1)]) == pytest.approx(-1)


def test_capacity_comparison_checks_model_and_each_provider(tmp_path):
    import analyze_qwen06b_spec295 as analysis
    import run_qwen06b_spec295_suite as suite

    providers = [dict(host_memory_gib=ram, cpu_threads=4, cpu_millicores=4000,
                      staging_gib=80, worker_count=1) for ram in (64, 41)]
    link = dict(bandwidth_mbps=1000)
    scenario = dict(scenario_id="case", providers=providers, topology=dict(link=link))
    actors = []
    for i, p in enumerate(providers):
        params = suite._provider_resources(p, i, link)
        actors.append(dict(id=f"provider-{i}", kind="provider",
                           resources=dict(cpus=params.pop("cpus")), parameters=params))
    raw = json.dumps(dict(actors=actors)).encode()
    (tmp_path / "deployment.json").write_bytes(raw)
    record = dict(configuration_sha256=hashlib.sha256(raw).hexdigest())
    facts = analysis._recorded_resources(record, tmp_path)
    assert facts["provider-1"]["limit-memory-mib"] == 41 * 1024
    assert not analysis._recorded_resources(dict(configuration_sha256="wrong"), tmp_path)
    a = dict(scenario_id="case", suite="S1", run_id="a", strategy="spec295-joint",
             status="COMPLETE", cost_ms=100, oracle_pass=True, input_digest="input",
             cleanup_ok=True, assertions_ok=True, provider_resources=facts, link=link,
             catalog_digest="same", physical_layouts=[[["provider-0", "stage", 0, 64, 0]]])
    b = dict(a, strategy="pp-equal", run_id="b",
             physical_layouts=[[["provider-0", "a", 0, 32, 0], ["provider-1", "b", 32, 64, 0]]])

    def matched(other):
        return analysis.aggregate_tier_b([a, other], {"scenarios": [scenario]})["scenario_costs"]

    assert matched(b)
    assert not matched(dict(b, catalog_digest="different"))
    providers.reverse()
    assert not matched(b)


@pytest.mark.parametrize("expected", [1, 57, 58])
def test_tensor_pilot_counts_whole_epoch_once(expected):
    import calibrate_qwen06b_cpu as calibration

    phases = {"onnx-adapter": {"calls": expected},
              "onnx-run-envelope": {"calls": expected, "kind": "backend",
                                    "exclusiveWallNs": 28_000_000}}
    assert calibration._tp_epoch_ms(phases, expected) == 28.0
    for delta in (-1, 1):
        with pytest.raises(calibration.CalibrationError):
            calibration._tp_epoch_ms(phases, expected + delta)
    phases["onnx-adapter"]["calls"] += 1
    with pytest.raises(calibration.CalibrationError):
        calibration._tp_epoch_ms(phases, expected)


def test_provider_pilot_uses_qualified_backend_epochs(tmp_path):
    import calibrate_qwen06b_cpu as calibration

    path = ROOT / "Experiments/fixtures/spec295-dataset/calibration-qwen36-27b-v2.json"
    doc = calibration.load_and_validate(path)
    name = "/test/worker"
    actor = dict(kind="provider", id="provider-0", identity=name, parameters={
        "onnx-cpu-threads": 4, "offer-backend": "onnxruntime-cpu", "limit-cpu-millicores": 4000})
    model = dict(content_digest=doc["source_digest"], precision=doc["precision"],
                 quantization_subtype=doc["quantization"])
    raw = json.dumps(dict(actors=[actor], requester=dict(catalog=dict(model=model)))).encode()
    (tmp_path / "deployment.json").write_bytes(raw)
    records, turns, lines = [], [], []
    for n in (1, 2):
        epochs = [dict(inferenceEpoch=i, phases={"onnx-run-envelope": dict(
            kind="backend", calls=1, exclusiveWallNs=ms * 64000000)})
                  for i, ms in enumerate([10, 1, 2, 3])]
        records.append(dict(type="request", requestId=str(n), role="r", provider=name,
                            attemptEpoch=1, admittedModelDigest="manifest", epochsExecuted=4,
                            completionAdmitted=True, admittedArtifactDigest="artifact",
                            planDigest="plan", providerBootId="boot",
                            workStatistics=dict(phaseComplete=True, complete=True,
                                                epochProfiling=True, epochs=epochs)))
        turns.append(dict(requestId=str(n), planDigest="plan", completed=True))
        lines.append(f"NDNSF_DI_NATIVE_SELECTION_ACCEPTED requestId={n} role=r epochMs={n} "
                     "attemptEpoch=1 manifestDigest=manifest tensorRank=0 "
                     f"provider={name} providerBootId=boot planDigest=plan layerBegin=0 "
                     "layerEnd=64 artifactDigest=artifact tensorDegree=1")
    (tmp_path / "provider-0.log").write_text("\n".join(lines))
    result = dict(configuration_sha256=hashlib.sha256(raw).hexdigest(), status="COMPLETE",
                  assertions_ok=True, cleanup_ok=True, oracle_pass=True, turns=turns,
                  workload=dict(input_tokens=4, generated_tokens=4),
                  provider_statistics={"provider-0": records}, catalog_digest=doc["source_digest"],
                  physical_layouts=[[["provider-0", "r", 0, 64, 0]]] * 2)
    output = tmp_path / "result.json"
    output.write_text(json.dumps(result))
    calibration.add_provider_pilot(doc, tmp_path)
    row, = doc["rows"]
    sample, = row["provider_compute"]
    assert sample["provider"] == name and sample["observed_at_ms"] == 2
    assert (sample["prefill_ms_per_layer"], sample["decode_ms_per_layer"]) == (10, 2)
    for bad in (dict(provider=""), dict(expires_at_ms=2), dict(generated_tokens=5),
                dict(input_tokens=0), dict(decode_ms_per_layer=float("nan"))):
        row["provider_compute"] = [dict(sample, **bad)]
        with pytest.raises(calibration.CalibrationError):
            calibration.validate_calibration(doc)
    row.pop("provider_compute")
    for field, value in [("catalog_digest", "other"), ("oracle_pass", False),
                         ("cleanup_ok", False), ("configuration_sha256", "bad")]:
        output.write_text(json.dumps(dict(result, **{field: value})))
        with pytest.raises(calibration.CalibrationError):
            calibration.add_provider_pilot(doc, tmp_path)
    for field, value in [("attemptEpoch", 2), ("providerBootId", "restart"),
                         ("admittedModelDigest", "other"), ("epochsExecuted", 3)]:
        original = records[1][field]
        records[1][field] = value
        output.write_text(json.dumps(result))
        with pytest.raises(calibration.CalibrationError, match="identity"):
            calibration.add_provider_pilot(doc, tmp_path)
        records[1][field] = original
    records[1]["workStatistics"]["epochs"].pop()
    output.write_text(json.dumps(result))
    with pytest.raises(calibration.CalibrationError, match="incomplete"):
        calibration.add_provider_pilot(doc, tmp_path)


def test_suite_finalize_scans_uncopied_large_provider_logs(tmp_path):
    suite = _load("spec295_suite", "Experiments/run_qwen06b_spec295_suite.py")
    attempt_dir = tmp_path / "attempt-1"
    evidence_root = tmp_path / "evidence"
    work_root = tmp_path / "work"
    attempt_dir.mkdir()
    evidence_root.mkdir()
    work_root.mkdir()

    # Duplicate file present in both dirs must only be counted once.
    (attempt_dir / "controller.log").write_text("BASELINE_FALLBACK\n")
    (evidence_root / "controller.log").write_text("BASELINE_FALLBACK\n")
    # Uncopied provider-0.log in evidence_root carrying an assertion token.
    (evidence_root / "provider-0.log").write_text("DANGLING_RESERVATION\n")
    counts = suite.count_assertions(attempt_dir, extra_dirs=(evidence_root,))
    assert counts["BASELINE_FALLBACK"] == 1
    assert counts["DANGLING_RESERVATION"] == 1

    # Now test finalize_result with clean uncopied provider-0.log in evidence_root.
    (attempt_dir / "controller.log").write_text("ok\n")
    (evidence_root / "controller.log").write_text("ok\n")
    plan_digest = "sha256:" + "a" * 64
    provider_lines = []
    stats_lines = []
    req_lines = []
    for idx in (1, 2):
        rid = f"/NDNSF/DI/REQUEST/test-{idx}"
        provider_lines.append(
            f"NDNSF_DI_NATIVE_SELECTION_ACCEPTED requestId={rid} "
            f"role=/LLM/Pipeline/Stage/0/Tensor/Rank/0 planDigest={plan_digest} "
            "layerBegin=0 layerEnd=64 tensorRank=0"
        )
        decision = {
            "score_mode": "request-cost-v2",
            "status": "SCORED",
            "fallback_reason": "",
            "score_ms": 100.0,
            "edge_costs": [],
            "role_costs": [],
        }
        req_lines.append(
            f"NDNSF_DI_NATIVE_PLACEMENT_DECISION requestId={rid} "
            f"strategy=native-observation-aware-v4 "
            f"decisionJson={json.dumps(decision, separators=(',', ':'))}"
        )
        stats_lines.append(json.dumps({
            "type": "workload-request",
            "requestIndex": idx,
            "requestId": rid,
            "planDigest": plan_digest,
            "responseStatus": True,
            "elapsedMs": 1234.5,
        }))
    (evidence_root / "provider-0.log").write_text("\n".join(provider_lines) + "\n")
    (attempt_dir / "requester.log").write_text("\n".join(req_lines) + "\n")
    (attempt_dir / "requester-statistics.jsonl").write_text("\n".join(stats_lines) + "\n")
    state = {
        "status": "STOPPED",
        "execution": "COMPLETE",
        "evidence_root": str(evidence_root),
        "cleanup": [{"forced": False, "status": "ZERO", "id": "provider-0"}],
        "facility": {"cleanup": []},
    }
    state_path = work_root / "state.json"
    state_path.write_text(json.dumps(state))
    result = {"providers": 1, "cluster_up_exit": 0, "score_mode": "request-cost-v2"}
    fake_proc = type("Proc", (), {"returncode": 0})()
    with patch.object(suite, "copy_attempt_evidence",
                      return_value={"directory": str(attempt_dir), "files": []}), \
         patch.object(suite, "_command", return_value=fake_proc):
        out = suite.finalize_result(
            result, attempt_dir, state, state_path, Path("/nonexistent"),
            oracle_log=attempt_dir / "oracle.log", work_root=work_root)
    assert out["status"] == "COMPLETE", out.get("failure")
    assert out.get("failure") is None
    assert out["assertions_ok"] is True
    assert out["oracle_pass"] is True
    assert out["physical_layouts"] == [
        [["provider-0", "/LLM/Pipeline/Stage/0/Tensor/Rank/0", 0, 64, 0]],
        [["provider-0", "/LLM/Pipeline/Stage/0/Tensor/Rank/0", 0, 64, 0]],
    ]


def test_hetero_pairs_are_matched_and_reproducible(tmp_path):
    import collections
    import generate_qwen06b_spec295_dataset as generator
    import analyze_qwen06b_spec295 as analysis

    generator.generate_hetero_pairs(tmp_path, 295)
    path = tmp_path / "hetero-v2.jsonl"
    digest = hashlib.sha256(path.read_bytes()).digest()
    generator.generate_hetero_pairs(tmp_path, 295)
    assert hashlib.sha256(path.read_bytes()).digest() == digest
    records = list(analysis.load_tier_a_dataset(path).values())
    assert len(records) == 4000
    axes = collections.Counter()
    for a, b in zip(records[::2], records[1::2]):
        assert a.pop("scenario_id")[:-1] == b.pop("scenario_id")[:-1]
        axis = a["suite"]
        axes[axis, a["split"]] += 1
        for row in (a, b):
            assert {p["site"] for p in row["resources"]} == {"local", "tiger"}
            assert len(row["resources"]) == row["provider_count"]
            assert all(p["device_memory_gib"] >= 22 for p in row["resources"]
                       if p["residency"] == "EXACT_LOADED")
        assert a != b
        if axis == "gpu_count":
            assert b["resources"].pop()["backend"] == "onnxruntime-cuda"
            b["provider_count"] -= 1
        elif axis == "workload":
            assert a["workload"]["expected_turns"] == b["workload"]["expected_turns"]
            b["workload"] = a["workload"]
        elif axis in ("bandwidth", "delay") or b["network"]["observation_state"] == "expired":
            key = {"bandwidth": "bandwidth_mbps", "delay": "delay_ms",
                   "availability": "observation_state"}[axis]
            b["network"][key] = a["network"][key]
        else:
            key = {"compute": "compute_time_factor", "cpu": "cpu_throttled_ratio",
                   "queue": "estimated_wait_ms", "residency": "residency",
                   "availability": "device_memory_gib", "vram": "device_memory_gib"}[axis]
            i = 0 if axis == "cpu" else 1
            b["resources"][i][key] = a["resources"][i][key]
        assert a == b
    assert len(axes) == 30
    for (_, split), count in axes.items():
        assert count == (120 if split == "calibration" else 40)


def test_search_quality_separates_pruning_from_ranking():
    import analyze_qwen06b_spec295 as analysis

    row = dict(scenario_id="a", split="heldout_test", status="COMPLETE",
               oracle_feasible_count=10, cost_ms=100, service_ms=80, strategy="oracle-best")
    joint = dict(row, strategy="spec295-joint", cost_ms=132, service_ms=112,
                 best_retained_ms=110, skeleton="PP-2", budget_exhausted=False,
                 lease_charge_parity=True, planning_ms=10, predicted_service_ms=102)
    stats = analysis.search_quality([row, joint], {"a": row})["heldout_test"]
    assert stats["regret"]["max"] == pytest.approx(0.32)
    assert stats["coverage_regret"]["max"] == pytest.approx(0.10)
    assert stats["ranking_regret"]["max"] == pytest.approx(0.20)


def test_actual_role_ranges_are_bound_to_provider_boot_and_artifact(tmp_path):
    from run_spec295_hybrid_minindn_tiger import provider_evidence

    path = tmp_path / "provider-0.log"
    row = ("runtime NDNSF_DI_RUNNER_REUSE_KEY role=/role rank=0 layers=0-14 "
           "artifact=first provider=/gpu bootId=b1\n")
    path.write_text(row + row + row.replace("b1", "b2").replace("0-14", "0-28"))
    assert provider_evidence(tmp_path)[0] == {
        ("/gpu", "b1", "/role", "first"): (0, 14),
        ("/gpu", "b2", "/role", "first"): (0, 28),
    }
    path.write_text(row + row.replace("0-14", "14-28"))
    with pytest.raises(ValueError, match="inconsistent role range"):
        provider_evidence(tmp_path)


@pytest.mark.parametrize("count", [1, 2, 5])
def test_experiment_turn_count_matches_frozen_deployment(tmp_path, count):
    from run_spec295_hybrid_minindn_tiger import verify_turns

    cfg = {"requester": {"turns": [{}] * count, "request": {"expected_turns": 6}}}
    reference = tmp_path / "oracle.log"
    reference.write_text("SPEC220_CPP_MODEL_REFERENCE_PASS " + json.dumps({
        "modelReference": {"rounds": [{"tokenIds": [i]} for i in range(count)]}}))
    (tmp_path / "requester.log").write_text("")
    requests, roles, logs = [], [], [
        "runtime NDNSF_DI_RUNNER_REUSE_KEY role=r layers=0-2 artifact=a provider=p bootId=b"]
    for i in range(count):
        ids = dict(requestId=str(i), generationId="g" + str(i))
        requests.append(json.dumps(dict(ids, requestIndex=i + 1, requestCount=count,
                                        responseStatus=True, leaseDrainConfirmed=True, error="",
                                        status="executed", planDigest="plan", elapsedMs=1)))
        (tmp_path / f"turn-{i}-output.json").write_text(json.dumps(
            dict(ids, generatedTokens=1, tokenIds=[i])))
        offer = dict(schema="DI_PLACEMENT_V3", request_id=str(i), provider="p",
                     boot_epoch="b", resources=[])
        logs.append('runtime NDNSF_DI_NATIVE_PROVIDER_ACK_DECISION payload="' +
                    json.dumps(offer) + '"')
        ev = dict(providerBootId="b", providerName="p", roles=["r"], requestId=str(i),
                  executionCompleted="true", realCompute="true", device={"kind": "cpu"},
                  runnerKind="onnxruntime-cpu", cpuFallbackUsed="false")
        roles.append(json.dumps(dict(type="request", requestId=str(i), provider="p", role="r",
                                     providerBootId="b", planDigest="plan", epochsExecuted=1,
                                     completionAdmitted=True, failureReason="", admittedArtifactDigest="a",
                                     startedProcessCpuNs=0, finishedProcessCpuNs=1, finalExecutionEvidence=ev)))
    (tmp_path / "provider-0.log").write_text("\n".join(logs))
    (tmp_path / "provider-0-statistics.jsonl").write_text("\n".join(roles))
    (tmp_path / "requester-statistics.jsonl").write_text("\n".join(requests))
    assert len(verify_turns(tmp_path, reference, external=True, fixed={"r": "p"},
                            deployment=cfg)) == count
    cfg["requester"]["turns"].append({})
    with pytest.raises(ValueError, match="incomplete or unrelated requests"):
        verify_turns(tmp_path, reference, external=True, fixed={"r": "p"}, deployment=cfg)


def test_cross_site_fixed_and_adaptive_share_assembly_ceiling(tmp_path, monkeypatch):
    import run_qwen06b_spec295_suite as suite
    from run_spec295_hybrid_minindn_tiger import make_adaptive_profile

    binary = tmp_path / "bin" / "DI_NativeRequester"
    binary.parent.mkdir()
    binary.touch()
    monkeypatch.setattr(suite, "derive_layout_catalog_with_prefix",
                        lambda source, counts, degrees, **kw:
                        (suite.derive_layout_catalog(source, counts, degrees), "fixture"))
    for layout in ("adaptive-joint", "single", "pp-equal", "pp-offset"):
        root = tmp_path / layout
        lease = None if layout == "single" else 180000
        path = make_adaptive_profile(root, layout, 2, 16, {}, root / "topo.conf",
                                     layout=layout, adaptive=layout == "adaptive-joint",
                                     prefix=tmp_path, provider_lease_ms=lease)
        providers = json.loads(path.read_text())["providers"]
        assert [p["resources"].get("admission-lease-ttl-ms") for p in providers] == [lease] * 2
        catalog = json.loads((root / "catalog.json").read_text())
        assert catalog["recipe"]["max_assembled_bytes"] == suite.FULL_MAX_ASSEMBLED_BYTES
        assert bool(catalog["splitter"].get("resources_from_whole_model")) == layout.startswith("pp-")


def test_shared_preparation_reuses_each_identity_independently(tmp_path):
    from types import SimpleNamespace
    import run_qwen06b_spec295_suite as suite

    host = tmp_path / 'optional'
    args = SimpleNamespace(model_cache=host, source_cache_base=tmp_path / 'owned')
    target = suite._shared_model_cache(args)
    assert not list(target.iterdir())
    for name in ('first', 'second'):
        source = host / name
        source.mkdir(parents=True)
        (source / 'cache-identity.json').write_text(json.dumps({'version': name}))
        (source / 'data').write_bytes(b'weights')
        suite._shared_model_cache(args)
        assert (target / name / 'data').samefile(source / 'data')
    stale = target / 'first' / 'cache-identity.json'
    stale.unlink()
    stale.write_text('{}')
    with pytest.raises(suite.SuiteError, match='identity mismatch'):
        suite._shared_model_cache(args)


def test_shared_model_views_use_nested_whole_objects_and_one_source(tmp_path):
    import run_qwen06b_spec295_suite as suite

    source = tmp_path / 'source'
    source.mkdir()
    objects = {f'/model/{i}': {'digest': suite.sha256_digest(bytes([i])), 'bytes': 100}
               for i in range(4)}
    suite.write_json(source / 'source.json', {'objects': objects})
    initial = {'p0': 'K0', 'p1': 'K25', 'p2': 'K75', 'p3': 'K2'}
    config = {'platform': {'kind': 'minindn'}, 'requester': {'model_input': {'mode': 'stored'}},
              'actors': [{'id': k, 'kind': 'provider', 'parameters': {}} for k in initial]}
    config['actors'].append({'id': 'remote', 'kind': 'provider', 'external': True})
    summary = suite.configure_shared_model(config, source, tmp_path / 'views', initial, seed=42)
    assert [summary[k]['visible_bytes'] for k in initial] == [0, 100, 300, 400]
    views = [suite.load_json(a['parameters']['experiment-shared-model'])
             for a in config['actors'][:-1]]
    assert all(Path(v['root']) == source for v in views)
    assert views[0]['visible'] == [] and views[3]['visible'] == 'all'
    assert set(views[1]['visible']) < set(views[2]['visible'])
    assert 'parameters' not in config['actors'][-1]
    assert list(source.iterdir()) == [source / 'source.json']
    with pytest.raises(suite.SuiteError):
        suite.configure_shared_model(config, source, tmp_path, {'p0': 'K0'}, seed=42)
    config['requester']['model_input']['mode'] = 'source-cache'
    with pytest.raises(suite.SuiteError):
        suite.configure_shared_model(config, source, tmp_path, initial, seed=42)


def test_cross_site_snapshot_needs_the_published_graph(tmp_path):
    from run_spec295_hybrid_minindn_tiger import check_published_root

    catalog = {"model": {"graph_digest": "cut-14"}, "recipe": {}}
    source = {"source_namespace": "weights"}
    config = {"actors": [{"kind": "requester", "identity": "/user"}],
              "requester": {"catalog": catalog, "model_input": source}}
    (tmp_path / "requester.json").write_text(json.dumps(
        dict(catalog=catalog, core={"requester_identity": "/user"}, cache_compatibility=source)))
    root = hashlib.sha256(b"root").hexdigest()
    (tmp_path / "requester.log").write_text(
        f"log NDNSF_DI_NATIVE_SELECTION_COMMITTED manifestDigest=sha256:{root} end\n")
    index = tmp_path / "index.txt"
    index.write_text("old 1 0 4\n")
    with pytest.raises(ValueError, match="absent"):
        check_published_root(config, tmp_path, tmp_path)
    index.write_text(f"{root} 1 1 4\n")
    pack = tmp_path / "pack-000001.bin"
    pack.write_bytes(b"_fake")
    with pytest.raises(ValueError, match="digest mismatch"):
        check_published_root(config, tmp_path, tmp_path)
    pack.write_bytes(b"_root")
    check_published_root(config, tmp_path, tmp_path)
    catalog["model"]["graph_digest"] = "cut-23"
    with pytest.raises(ValueError, match="different Requester, graph or recipe"):
        check_published_root(config, tmp_path, tmp_path)


def test_cross_site_fixed_control_preserves_order_and_rejects_adaptive_catalog():
    from run_spec295_hybrid_minindn_tiger import fix_placement

    split = {"roles": ["/first", "/last"], "adaptive": True}
    request = {"placement_strategy": "v4", "placement_calibration": {}, "max_candidates": 8}
    requester = {"catalog": {"splitter": split}, "request": request}
    config = {"requester": requester, "actors": [
        {"id": key, "identity": "/" + key, "kind": "provider"} for key in ("cpu", "gpu")]}
    with pytest.raises(ValueError, match="concrete layout"):
        fix_placement(config, ["gpu", "cpu"])
    split["adaptive"] = False
    fix_placement(config, ["gpu", "cpu"])
    assert requester["fixed_placement"]["role_providers"] == {"/first": "/gpu", "/last": "/cpu"}
    assert request == {"max_candidates": 8}
    config["actors"].append({"id": "gpu2", "identity": "/gpu2", "kind": "provider"})
    split["tensor_degrees"] = [2, 1]
    with pytest.raises(ValueError, match="one owner"):
        fix_placement(config, ["gpu", "cpu"])
    fix_placement(config, ["gpu", "gpu2", "cpu"])
    assert requester["fixed_placement"]["role_providers"] == {
        "/first/Tensor/Rank/0": "/gpu", "/first/Tensor/Rank/1": "/gpu2",
        "/last/Tensor/Rank/0": "/cpu"}


def test_tiger_exclusive_gpu_bindings_across_turns():
    from run_spec295_hybrid_minindn_tiger import check_gpu_bindings

    def role(provider, uuid):
        return dict(provider=provider, device="cuda", uuid=uuid)

    devices = {"A", "B"}
    first = dict(roles=[role("p1", "A"), role("p2", "B")])
    # A CPU-only decision can leave the allocated GPUs idle.
    check_gpu_bindings([dict(roles=[dict(device="cpu")])], devices)
    check_gpu_bindings([first, first], devices)
    with pytest.raises(ValueError, match="shared"):
        check_gpu_bindings([dict(roles=[role("p1", "A"), role("p2", "A")])], devices)
    with pytest.raises(ValueError, match="changed"):
        check_gpu_bindings([first, dict(roles=[role("p1", "B")])], devices)
    with pytest.raises(ValueError, match="unallocated"):
        check_gpu_bindings([first], {"A"})


@pytest.mark.parametrize("fault", ["none", "old-boot", "missing-release", "failed", "forced"])
def test_join_two_minindn_owners(tmp_path, monkeypatch, fault):
    import run_spec295_hybrid_minindn_tiger as hybrid

    def put(name, value):
        hybrid.write_json(tmp_path / (name + ".json"), value)

    for site in ("local", "peer"):
        put(site + "-check", dict(platform="minindn", status="CONFIGURATION_CHECKED",
                                  deployment_id="pair", configuration_digest="sha256:" + "b" * 64))
        for action in ("up", "status", "down"):
            put(site + "-" + action, dict(
                deployment_id="pair", boot_id=site, status="STOPPED",
                execution="EXTERNAL_UNVERIFIED", requester=dict(exit_code=0),
                failure="CHILD_EXIT" if fault == "failed" and site == "local" else None,
                cleanup=[dict(status="ZERO", forced=fault == "forced" and site == "peer")]))
    edge = dict(boot_id="peer", deployment_id="pair", configuration_sha256="b" * 64,
                release_sha256="a" * 64)
    window = dict(edge)
    if fault == "old-boot":
        window["boot_id"] = "prior"
    if fault == "missing-release":
        window.pop("release_sha256")
    put("requester-edge", edge)
    put("service-window", window)
    put("uplink", {"edge": edge, "window": window})
    monkeypatch.setattr(hybrid, "verify_turns", lambda *args, **kwargs: [{"roles": []}])
    if fault == "none":
        assert hybrid.verify_minindn_pair(tmp_path, None)["boots"]["peer"] == "peer"
    else:
        with pytest.raises(ValueError):
            hybrid.verify_minindn_pair(tmp_path, None)


def test_qwen_cuda_assignment_is_bound_to_node_and_preserves_host_limits():
    from run_spec295_hybrid_minindn_tiger import bind_qwen_cuda

    node = dict(id="p1", gpu_devices=["GPU-1"])
    actor = dict(kind="provider", node="p1", resources={"cpus": 2},
                 parameters={"limit-memory-mib": 16384, "onnx-cpu-threads": 2,
                             "limit-nic-mbps": 1000})
    for device, size in [("GPU-0", 8192), ("GPU-1", 0), ("GPU-1", True)]:
        with pytest.raises(ValueError, match="CUDA assignment"):
            bind_qwen_cuda(actor, node, device, size)
    bind_qwen_cuda(actor, node, "GPU-1", 3072)
    assert actor["resources"] == {"cpus": 2, "gpu_devices": ["GPU-1"]}
    assert actor["parameters"] == {
        "limit-nic-mbps": 1000, "limit-memory-mib": 16384,
        "offer-backend": "onnxruntime-cuda", "limit-device-memory-mib": 3072,
        "declared-cpu-ops": "GroupQueryAttention"}


def test_site_projections_require_complementary_owners_and_stable_actor_ids():
    from run_spec295_hybrid_minindn_tiger import check_site_owners

    owner = dict(id="p0", kind="provider", identity="/group/0", external=False)
    local = dict(network={"group": "/group"}, actors=[owner])
    peer = dict(local, actors=[dict(owner, external=True)])
    check_site_owners(local, peer)
    with pytest.raises(ValueError, match="ownership"):
        check_site_owners(local, local)
    peer["actors"][0]["id"] = "p1"
    with pytest.raises(ValueError, match="ownership"):
        check_site_owners(local, peer)


def test_spec295_native_rank_bounds_are_measured_by_provider():
    collection = _load("spec295_collection", "Experiments/spec295_collection.py")
    owners = [[name, "onnxruntime-cpu", "cpu"] for name in ("/a", "/b", "/c")]
    action = ["Hybrid", [2, 1], [[2, 3], [[], []]], owners]
    execution = [{"provider": name, "layers": bounds}
                 for name, bounds in (("/c", [2, 3]), ("/b", [0, 2]), ("/a", [0, 2]))]
    collection.check_executed_layers(action, execution)
    execution[1]["layers"] = [0, 3]
    with pytest.raises(ValueError, match="RUNNER_LAYERS"):
        collection.check_executed_layers(action, execution)


@pytest.mark.parametrize('owner,mbps', [('local', 50), ('peer', 500)])
def test_two_star_repo_uses_one_leaf_and_one_rate_limit(tmp_path, owner, mbps):
    import run_spec295_hybrid_minindn_tiger as hybrid
    import run_qwen06b_spec295_suite as suite

    base = tmp_path / 'base'
    (base / 'inputs').mkdir(parents=True)
    (base / 'inputs/trust-schema.conf').write_text('trust')
    nodes = [dict(id=n, host=n, nfd={}) for n in ('provider0', 'provider1', 'requester', 'router')]
    actors = []
    for name in ('requester', 'controller', 'artifact-authority', 'repo', 'provider-0', 'provider-1'):
        provider = name.startswith('provider-')
        home = base / 'credentials' / name
        home.mkdir(parents=True)
        params = {}
        if provider:
            (home / 'map.json').write_text('{}')
            params['recipient-key-map'] = str(home / 'map.json')
        actors.append(dict(kind='provider' if provider else name, id=name, identity='/' + name,
                           node=name.replace('-', '') if provider else 'requester',
                           external=False, credential_home=str(home), resources={}, parameters=params))
    model = dict(mode='source', repo_target=dict(provider_identity='/repo', repo_node='/repo',
                                                service_prefix='/repo-service'))
    config = dict(actors=actors, nodes=nodes, model={}, security={}, storage={},
                  requester=dict(model_input=model),
                  network=dict(repo_service='/repo-service'),
                  platform=dict(kind='minindn', topology=str(base / 'inputs/topology.conf')))
    hybrid.write_json(base / 'deployment.json', config, 0o600)
    args = dict(repo_site=owner, repo_mbps=mbps)
    bundle = tmp_path / 'tiger'
    allocation = (base, bundle, '/project/demo/test', 'compute', '192.0.2.1', 6444,
                  'rtx_6000', {'provider-1': 8192})
    if owner == 'local':
        with pytest.raises(ValueError, match='without a source cache'):
            hybrid.project_tiger(*allocation, peer='192.0.2.2', publication=base, **args)
        tiger = hybrid.project_tiger(*allocation, peer='192.0.2.2', **args)
        assert {a['id'] for a in tiger['actors'] if a['external']} == {
            'requester', 'provider-0', 'repo'}
        assert not (bundle / 'credentials/repo').exists()
        assert not (bundle / 'source').exists()
        assert 'source_cache_payloads' not in tiger['platform']
    else:
        with pytest.raises(ValueError, match='workstation Repo'):
            hybrid.project_tiger(*allocation, peer='192.0.2.2', **args)
        assert not bundle.exists()
    peer = hybrid.project_minindn_peer(base, tmp_path / 'bundle', tmp_path / 'remote',
                                       tmp_path / 'prefix', tmp_path / 'gateway', None,
                                       tokenizer=tmp_path / 'tokenizer', **args)
    local = hybrid.project_workstation(base, tmp_path / 'edge', '0' * 64, '0' * 64,
                                        cpu_threads=4, cpu_mib=16384, mbps=1000, delay_us=50, **args)
    hybrid.check_site_owners(local, peer)
    if owner == 'local':
        hybrid.check_site_owners(local, tiger)
    for site, dep in [('local', local), ('peer', peer)]:
        rows = dep['platform']['egress']
        assert len(rows) == 2 * (len(dep['nodes']) - 1)
        assert {r['from'] for r in rows} == {n['host'] for n in dep['nodes']}
        assert [(r['from'], r['to'], r['mbps']) for r in rows if r['mbps'] != 1000] == (
            [('repo', 'router', mbps)] if owner == site else [])
    assert (tmp_path / 'bundle/credentials/repo').exists() == (owner == 'peer')
    assert not (tmp_path / 'bundle/credentials/requester').exists()
    source = tmp_path / 'shared'
    source.mkdir()
    suite.write_json(source / 'source.json', dict(objects={}))
    suite.configure_shared_model(peer, source, tmp_path / 'views', {'provider-1': 'K0'}, seed=1)
    model['repo_target']['repo_node'] = '/wrong'
    with pytest.raises(ValueError, match='matching Repo'):
        hybrid._repo_leaf(config, owner, **args)


@pytest.mark.parametrize('fault', ['missing', 'duplicate', 'site', 'rate', 'provider'])
def test_complete_simulation_graph_is_distinct_from_probed_edges(fault):
    import analyze_qwen06b_spec295 as analysis
    import generate_qwen06b_spec295_dataset as generator

    for count in (1, 2, 10):
        scene = generator._training_scene(295, count, count > 1, 'coverage', None, None)
        generator._training_conditions(scene, False)
        analysis._check_training_network(scene)
    assert len(scene['paths']) == 90
    if fault == 'missing':
        scene['paths'].pop()
    elif fault == 'duplicate':
        scene['paths'][0] = scene['paths'][1]
    elif fault == 'site':
        scene['network']['repo_site'] = 2
    elif fault == 'rate':
        scene['paths'][0]['goodput_mbps'] = 0
    else:
        scene['resources'].reverse()
    with pytest.raises(ValueError, match='simulated'):
        analysis._check_training_network(scene)


def test_mixed_attention_profile_reserves_longest_independent_turn():
    import run_qwen06b_spec295_suite as suite
    from types import SimpleNamespace

    base, _, catalog, options, recipe = suite.model_inputs(SimpleNamespace(model_dir=None))
    split = catalog["splitter"]
    role, = split["roles"]
    split["resources_by_role"][role]["kv_bytes"] = 1
    recipe["modelContract"] = dict(
        layer_types=["linear_attention", "full_attention"] * 14,
        linear_num_key_heads=2, linear_key_head_dim=4, linear_num_value_heads=4,
        linear_value_head_dim=8, linear_conv_kernel_dim=4, num_key_value_heads=2,
        head_dim=8, max_position_embeddings=128)
    provider = dict(cpu_threads=1, cpu_millicores=1000, host_memory_gib=8,
                    staging_gib=16, worker_count=1, disk_media="nvme")
    link = dict(bandwidth_mbps=1000, delay_us=50, jitter_us=0, loss_percent=0)
    scenario = dict(scenario_id="mixed", suite="R14", providers=[provider] * 2,
                    topology=dict(link=link, providers=2, kind="star"),
                    workload=dict(input_tokens=2, generated_tokens=2, expected_turns=2),
                    placement=dict(expected_turns=2, queue_wait_bound_ms_per_item=200))

    def reserve(capacity=None):
        _, files, _ = suite.build_profile(
            scenario, "spec295-joint", "mixed", base_profile=base, full_catalog=catalog,
            generation_options=options, recipe=recipe, calibration_bytes=b"", adaptive=True,
            score_mode="network-only", context_capacity=capacity)
        return json.loads(files["catalog.json"])["splitter"]["resources_by_role"][role]["kv_bytes"]

    # Fixed state is a 48 x 3 convolution history plus a 32 x 4 recurrent matrix.
    assert reserve() == 28 * (48 * 3 + 32 * 4) * 4
    assert reserve(128) == 28 * 2 * 2 * 128 * 8 * 4
    assert split["resources_by_role"][role]["kv_bytes"] == 1
    for bad in (3, 129, 8.5, True):
        with pytest.raises(suite.ProfileError, match="context"):
            reserve(bad)
    split["resources_by_role"][role]["kv_bytes"] = 1 << 26
    assert reserve(128) == 1 << 26


def test_ten_provider_star_profile_preserves_all_egress_directions():
    import run_qwen06b_spec295_suite as suite
    from types import SimpleNamespace

    base, _, catalog, options, recipe = suite.model_inputs(SimpleNamespace(model_dir=None))
    provider = dict(cpu_threads=1, cpu_millicores=1000, host_memory_gib=8,
                    staging_gib=16, worker_count=1, disk_media="nvme")
    link = dict(bandwidth_mbps=1000, delay_us=50, jitter_us=0, loss_percent=0)
    scenario = dict(scenario_id="ten", suite="R14", providers=[provider] * 10,
                    topology=dict(link=link, providers=10, kind="star"),
                    workload=dict(input_tokens=16, generated_tokens=16, expected_turns=2),
                    placement=dict(expected_turns=2, queue_wait_bound_ms_per_item=200))
    profile, _, _ = suite.build_profile(
        scenario, "spec295-joint", "ten", base_profile=base, full_catalog=catalog,
        generation_options=options, recipe=recipe, calibration_bytes=b"", score_mode="network-only")
    edges = profile["platform"]["egress"]
    leaves = ["requester"] + [f"provider{i}" for i in range(10)]
    assert len(edges) == 22
    assert {(e["from"], e["to"]) for e in edges} == {
        pair for leaf in leaves for pair in [(leaf, "router"), ("router", leaf)]}


def test_tiger_strata_projects_only_the_local_cache_root_to_providers(tmp_path):
    import run_spec295_hybrid_minindn_tiger as hybrid
    base = tmp_path / "base"
    (base / "inputs").mkdir(parents=True)
    (base / "inputs/trust-schema.conf").write_text("trust")
    name = "a" * 64
    catalog = dict(splitter=dict(kind="GGUF_FOLDER", adaptive=True),
                   source=dict(digest="sha256:" + name, model_manifest_digest="sha256:" + name,
                               gguf_folder="/local/source"),
                   recipe=dict(backend_abi="ndnsf-di-gguf-strata-greedy-v1"))
    sampling = dict(mode="RANDOM_FEASIBLE", use_policy_scores=False)
    requester = dict(model_input=dict(mode="source"), request=dict(sampling=sampling),
                     turns=[{}], catalog=catalog)
    actors = []
    for actor_id in ("one", "two"):
        home = base / actor_id
        home.mkdir()
        mapping = home / "map.json"
        hybrid.write_json(mapping, {})
        actors.append(dict(id=actor_id, kind="provider", credential_home=str(home), resources={},
                           parameters={"recipient-key-map": str(mapping), "onnx-cpu-threads": 4,
                                       "selection-provisioned": True}))
    hybrid.write_json(base / "deployment.json", dict(requester=requester, storage={}, actors=actors))
    args = (base, tmp_path / "bundle", "/project/demo/test", "compute", "192.0.2.1", 6444,
            "h100_80gb", {"one": 40960, "two": 24576})
    root = "/project/demo/strata"
    with pytest.raises(ValueError, match="sampled local Strata"):
        hybrid.project_tiger(*args, cache=root, repo_site="peer")
    result = hybrid.project_tiger(*args, cache=root)
    output = result["requester"]
    assert output["catalog"]["source"]["gguf_folder"] == root + "/" + name
    assert output["request"]["sampling"] == sampling
    for i, actor in enumerate(result["actors"]):
        params = actor["parameters"]
        assert params["offer-backend"] == "gguf-strata-folder-cuda"
        assert params["gguf-strata-cache-root"] == root
        assert "declared-cpu-ops" not in params and "onnx-cpu-threads" not in params
        assert params["limit-device-memory-mib"] == (40960, 24576)[i]
        assert actor["resources"]["gpu_devices"] == [f"allocated:{i}"]


def test_tiger_requester_keeps_native_sampling_without_local_cpu_calibration(tmp_path):
    import run_spec295_hybrid_minindn_tiger as hybrid
    base = tmp_path / "base"
    home = base / "gpu"
    home.mkdir(parents=True)
    (base / "inputs").mkdir()
    (base / "inputs/trust-schema.conf").write_text("trust")
    mapping = home / "map.json"
    hybrid.write_json(mapping, {})
    sampling = {"mode": "RANDOM_FEASIBLE", "use_policy_scores": False}
    request = dict(placement_strategy="native-observation-aware-v4", sampling=sampling,
                   placement_score_mode="request-cost-v2", placement_calibration={"path": "local"})
    requester = dict(model_input=dict(mode="source-cache", source_directory="/local/cache/ns",
                                      source_namespace="sha256:ns"), request=request,
                     catalog={"splitter": dict(adaptive=True, roles=["one"])}, turns=[{}])
    provider = dict(id="gpu", kind="provider", credential_home=str(home), resources={},
                    parameters={"recipient-key-map": str(mapping)})
    hybrid.write_json(base / "deployment.json", dict(requester=requester, storage={}, actors=[provider]))
    result = hybrid.project_tiger(base, tmp_path / "bundle", "/project/demo/test", "compute",
                                  "192.0.2.1", 6444, "rtx_6000", {"gpu": 8192},
                                  cache="/project/demo/cache/ns")
    assert "fixed_placement" not in result["requester"]
    assert result["requester"]["request"] == dict(
        placement_strategy="native-observation-aware-v4", sampling=sampling)
    assert result["requester"]["turns"][0]["output_file"] == "/project/demo/test/outputs/turn-0-output.json"
    assert result["actors"][0]["resources"]["gpu_devices"] == ["allocated:0"]


@pytest.mark.parametrize("cpus", [(8, 8), (2, 6)])
def test_tiger_projection_respects_each_provider_allocation(tmp_path, cpus):
    import run_spec295_hybrid_minindn_tiger as hybrid

    base = tmp_path / "base"
    (base / "inputs").mkdir(parents=True)
    (base / "inputs/trust-schema.conf").write_text("trust")
    actors = []
    for index, cores in enumerate(cpus):
        home = base / f"gpu-{index}"
        home.mkdir()
        hybrid.write_json(home / "map.json", {})
        actors.append(dict(id=home.name, kind="provider", credential_home=str(home),
                           resources=dict(cpus=cores), parameters={
                               "recipient-key-map": str(home / "map.json"),
                               "limit-memory-mib": 131072,
                               "limit-cpu-millicores": cores * 1000 - index * 500}))
    source = dict(mode="source-cache", source_directory="/local/cache/ns",
                  source_namespace="sha256:ns")
    requester = dict(model_input=source, request=dict(sampling=dict(use_policy_scores=False)),
                     turns=[{}])
    hybrid.write_json(base / "deployment.json", dict(requester=requester, storage={}, actors=actors))
    result = hybrid.project_tiger(base, tmp_path / "bundle", "/project/demo/test", "compute",
                                  "192.0.2.1", 6444, "h100_80gb",
                                  {"gpu-0": 24576, "gpu-1": 40960},
                                  cache="/project/demo/cache/ns")
    slurm = result["platform"]["slurm"]
    assert slurm["cpusPerTask"] == result["nodes"][0]["cpus"] == sum(cpus) + 4
    assert slurm["memory"] == "272G"
    for original, projected in zip(actors, result["actors"]):
        assert projected["resources"]["cpus"] == original["resources"]["cpus"]
        for limit in ("limit-cpu-millicores", "limit-memory-mib"):
            assert projected["parameters"][limit] == original["parameters"][limit]
    actors[0]["parameters"]["limit-cpu-millicores"] += 1
    hybrid.write_json(base / "deployment.json", dict(requester=requester, storage={}, actors=actors))
    with pytest.raises(ValueError, match="invalid Tiger Provider allocation"):
        hybrid.project_tiger(base, tmp_path / "invalid", "/project/demo/test", "compute",
                             "192.0.2.1", 6444, "h100_80gb",
                             {"gpu-0": 24576, "gpu-1": 40960}, cache="/project/demo/cache/ns")
    assert not (tmp_path / "invalid").exists()

def test_strata_reference_requires_matching_material_and_turn(tmp_path):
    import hashlib
    import run_spec295_hybrid_minindn_tiger as hybrid
    pin = lambda data: "sha256:" + hashlib.sha256(data).hexdigest()
    catalog = dict(source=dict(model_manifest_digest=pin(b"source")),
                   recipe=dict(artifact_profile_digest=pin(b"profile")))
    rounds = [dict(tokenIds=[10, 20], optionsDigest=pin(b"opts"), inputDigest=pin(b"ids"))]
    ref = tmp_path / "ref.json"
    hybrid.write_json(ref, dict(schema="spec295-strata-whole-reference-v1",
                                sourceDigest=pin(b"source"), profileDigest=pin(b"profile"),
                                rounds=rounds))
    (tmp_path / "turn-0-options.json").write_bytes(b"opts")
    ids = tmp_path / "turn-0-input.bin"
    ids.write_bytes(b"ids")
    assert hybrid.reference_rounds(tmp_path, ref, catalog) == rounds
    ids.write_bytes(b"other")
    with pytest.raises(ValueError, match="input mismatch"):
        hybrid.reference_rounds(tmp_path, ref, catalog)
    catalog["recipe"]["artifact_profile_digest"] = pin(b"other")
    with pytest.raises(ValueError, match="material mismatch"):
        hybrid.reference_rounds(tmp_path, ref, catalog)
    with pytest.raises(ValueError, match="independent oracle"):
        hybrid.reference_rounds(tmp_path, ref, None)


def test_strata_range_comes_from_this_provider_selection(tmp_path):
    from run_spec295_hybrid_minindn_tiger import provider_evidence

    log = tmp_path / "provider-0.log"
    row = ("runtime NDNSF_DI_NATIVE_SELECTION_ACCEPTED requestId=r planDigest=p provider=/gpu "
           "providerBootId=b role=/stage artifactDigest=a layerBegin=15 layerEnd=40\n")
    other = row.replace("requestId=r", "requestId=s").replace("layerBegin=15", "layerBegin=4")
    log.write_text(row + other)
    assert provider_evidence(tmp_path, strata=True)[0] == {
        ("r", "p", "/gpu", "b", "/stage", "a"): (15, 40),
        ("s", "p", "/gpu", "b", "/stage", "a"): (4, 40),
    }
    log.write_text(row + row.replace("layerBegin=15", "layerBegin=4"))
    with pytest.raises(ValueError, match="inconsistent role range"):
        provider_evidence(tmp_path, strata=True)
