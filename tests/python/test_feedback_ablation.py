"""Offline Spec300 feedback-matrix contracts; no MiniNDN process is launched."""
import copy
from collections import Counter
import hashlib
import importlib.util
import json
from pathlib import Path
import sys

import pytest


ROOT = Path(__file__).resolve().parents[2]
BENEFITS = ROOT / "Experiments/system-benefits"
sys.path.insert(0, str(BENEFITS))


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


MATRIX = load("spec300_feedback_matrix", BENEFITS / "run_spec206_matrix.py")
ANALYSIS = load("spec300_feedback_analysis", ROOT / "scripts/analyze-spec206-matrix.py")
SEEDS = [30000, 30005, 30010, 30003, 30004, 30009,
         30002, 30007, 30008, 30001, 30006, 30011]
ORDERS = [
    ("FEEDBACK", "ACK_ALL_USER_FILTER", "ACK_ALL"),
    ("ACK_ALL", "ACK_ALL_USER_FILTER", "FEEDBACK"),
    ("ACK_ALL_USER_FILTER", "FEEDBACK", "ACK_ALL"),
    ("FEEDBACK", "ACK_ALL_USER_FILTER", "ACK_ALL"),
    ("ACK_ALL_USER_FILTER", "ACK_ALL", "FEEDBACK"),
    ("ACK_ALL_USER_FILTER", "FEEDBACK", "ACK_ALL"),
    ("FEEDBACK", "ACK_ALL", "ACK_ALL_USER_FILTER"),
    ("ACK_ALL_USER_FILTER", "ACK_ALL", "FEEDBACK"),
    ("ACK_ALL", "FEEDBACK", "ACK_ALL_USER_FILTER"),
    ("FEEDBACK", "ACK_ALL", "ACK_ALL_USER_FILTER"),
    ("ACK_ALL", "ACK_ALL_USER_FILTER", "FEEDBACK"),
    ("ACK_ALL", "FEEDBACK", "ACK_ALL_USER_FILTER"),
]


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def digest_text(value):
    return hashlib.sha256(value.encode()).hexdigest()


def write_json(path, value):
    path.write_text(json.dumps(value, sort_keys=True, indent=2) + "\n")


def eligible_at_arrival(seed, task):
    changes = MATRIX.expected_availability(seed)[0]["changes"]
    full = next(row["available"] for row in reversed(changes)
                if row["offset_ms"] <= task["arrival_ms"])
    return task["class"] == "memory" or full


def synthetic_run(seed, arm, success_tasks, *, ip_bytes=1024 * 13, failures=False):
    tasks = MATRIX.planned_tasks(seed)
    outcomes = [{"task": task["task"], "class": task["class"],
                 "a_eligible_at_arrival": eligible_at_arrival(seed, task),
                 "success": task["task"] in success_tasks,
                 "client_success": task["task"] in success_tasks,
                 "latency_ms": 100.0 + task["task"] if task["task"] in success_tasks
                 else 2000.0 + task["task"],
                 "provider": "A" if task["task"] % 2 else "B"}
                for task in tasks]
    decisions = [{"task": task["task"], "attempt": 1, "decision": "selected",
                  "callback_ms": 1.0, "candidates": 2, "resource_eligible": 1,
                  "remaining": 1} for task in tasks]
    successes = sum(row["success"] for row in outcomes)
    return {
        "arm": arm, "condition": "task-busy",
        "run_id": f"b{seed}-d0-p4700-{arm}",
        "tasks": len(tasks), "successes": successes,
        "client_successes": successes,
        "outcomes": outcomes, "attempts": len(tasks),
        "late_executions": 0, "duplicate_executions": 0,
        "diagnostics": {
            "decisions": decisions,
            "explicit_declines": 0,
            "eligible_executions": successes,
            "ineligible_executions": len(tasks) - successes,
            "empty_selections": 0, "absent_selections": 0,
        },
        "traffic": {"ip_bytes": ip_bytes, "ip_packets": 13,
                    "pcap_sha256": digest_text(arm + str(seed) + str(ip_bytes))},
        "native_receipt": {"qualified": True, "tasks": len(tasks)},
    }


def synthetic_receipt(seed, success_by_arm=None):
    success_by_arm = success_by_arm or {}
    runs = [synthetic_run(seed, arm, success_by_arm.get(arm, set(range(1, 14))))
            for arm in MATRIX.feedback_order(seed)]
    return {"schema": MATRIX.FEEDBACK_CONTRACT["reanalysis_schema"],
            "manifest_sha256": digest_text("manifest" + str(seed)),
            "plan_sha256": digest_text("plan" + str(seed)),
            "analyzer_sha256": digest_text("analyzer"),
            "purpose": "qualification", "runs": runs}


def make_cell(directory, seed, success_by_arm=None):
    directory.mkdir(parents=True)
    plan = {"version": 1, "window_ms": 60000, "period_ms": 4700,
            "tasks": MATRIX.planned_tasks(seed)}
    write_json(directory / "task-plan.json", plan)
    traces = MATRIX.expected_availability(seed)
    for index, trace in enumerate(traces):
        write_json(directory / f"availability-{index}.json", trace)
    runs = []
    for arm in MATRIX.feedback_order(seed):
        label = f"b{seed}-d0-p4700-{arm}"
        (directory / (label + "-relay-any.pcap")).write_bytes(b"pcap-" + label.encode())
        runs.append({"id": label, "arm": arm, "user_exit": 0,
                     "ack_all": arm != "FEEDBACK", "exclude_declined": True,
                     "filter_resources": arm != "ACK_ALL",
                     "session": "s-" + label, "group": "g-" + label,
                     "record_oracle": {"result": {"qualified": True}}})
    certificates = {"root.cert": digest_text("root"),
                    "leaf-a.cert": digest_text("leaf")}
    manifest = {
        "schema": MATRIX.FEEDBACK_CONTRACT["manifest_schema"],
        "seed": seed, "status": "RUN_COMPLETE", "condition": "task-busy",
        "retry_policy": MATRIX.FEEDBACK_CONTRACT["retry_policy"],
        "post_selection_wait": True, "recovery_condition": "prepared",
        "force_unavailable": False, "record_oracle": {"qualified": True},
        "writer_released": True,
        "network_stopped": True, "workspace_unlocked": True,
        "window_ms": 60000, "period_ms": 4700, "dwell_ms": 0,
        "handler_ms": 5, "logical_deadline_ms": 2000, "max_attempts": 3,
        "attempt_ms": 600, "ack_ms": 250, "settling_idle_ms": 10000,
        "task_plan": {"file": "task-plan.json",
                      "sha256": digest(directory / "task-plan.json")},
        "availability_trace": {"profile": "fast", "files": [
            {"file": f"availability-{index}.json",
             "producer": trace["producer"],
             "sha256": digest(directory / f"availability-{index}.json")}
            for index, trace in enumerate(traces)]},
        "arm_order": MATRIX.feedback_order(seed), "runs": runs,
        "git_head": digest_text("head")[:40],
        "tracked_diff_sha256": digest_text("diff"),
        "source_sha256": {
            "run_spec206_matrix.py": digest_text("matrix"),
            "analyze-spec206-matrix.py": digest_text("analysis"),
            "run_dynamic.py": digest_text("runner"),
        },
        "binaries": {"/usr/local/bin/ndnsf-dynamic-oracle": digest_text("oracle"),
                     "/usr/local/bin/ndnsf-dynamic-user": digest_text("user")},
        "libraries": {"/usr/local/lib/libfixture.so": digest_text("library")},
        "configuration": {"hello.policies": digest_text("policy"),
                          "trust-schema.conf": digest_text("trust")},
        "ndn_certificates": certificates, "inherited_environment": {},
    }
    write_json(directory / "manifest.json", manifest)
    receipt = synthetic_receipt(seed, success_by_arm)
    for run in receipt["runs"]:
        run["traffic"]["pcap_sha256"] = digest(
            directory / (run["run_id"] + "-relay-any.pcap"))
    receipt["manifest_sha256"] = digest(directory / "manifest.json")
    receipt["plan_sha256"] = digest(directory / "task-plan.json")
    receipt["analyzer_sha256"] = digest(BENEFITS / "analyze_spec206.py")
    write_json(directory / "reanalysis.json", receipt)
    return directory, manifest, receipt


def stats_block(seed, success_by_arm, index=1):
    return {"index": index, "seed": seed, "archive": "block-01-task-busy-fast",
            "manifest_sha256": digest_text("manifest"), "reanalysis_sha256": digest_text("receipt"),
            "runs": {run["arm"]: run for run in synthetic_receipt(seed, success_by_arm)["runs"]}}


def test_frozen_seed_order_registers_every_rotation_twice():
    assert MATRIX.FEEDBACK_CONTRACT["seeds"] == SEEDS
    assert [tuple(MATRIX.feedback_order(seed)) for seed in SEEDS] == ORDERS
    assert Counter(ORDERS) == Counter({order: 2 for order in set(ORDERS)})
    assert all(sum(order[position] == arm for order in ORDERS) == 4
               for position in range(3) for arm in MATRIX.FEEDBACK_CONTRACT["arms"])
    assert [MATRIX.cell_name(index) for index in range(3)] == [
        "block-01-task-busy-fast", "block-02-task-busy-fast",
        "block-03-task-busy-fast"]


def test_legacy_matrix_contract_is_unchanged():
    assert MATRIX.CONTRACT["schema"] == "ndnsf-spec206-formal-matrix-v2"
    assert MATRIX.CONTRACT["seeds"] == [20621, 20622, 20623, 20624, 20625]
    assert ANALYSIS.ARMS == ("SOLICIT", "NSC", "GRPC")


def test_complete_cell_and_receipt_are_accepted(tmp_path):
    directory, manifest, receipt = make_cell(tmp_path / MATRIX.cell_name(0), 30000)
    assert MATRIX.validate_feedback_cell(directory, 30000) == manifest
    assert MATRIX.validate_feedback_reanalysis(
        directory, manifest, 30000, receipt) == receipt


@pytest.mark.parametrize("field,value", [
    ("schema", "ndnsf-feedback-ablation-v1"),
    ("status", "PARTIAL"),
    ("retry_policy", "retry-all"),
    ("post_selection_wait", False),
    ("arm_order", ["ACK_ALL_USER_FILTER", "FEEDBACK", "ACK_ALL"]),
    ("task_plan", {"file": "task-plan.json", "sha256": "0" * 64}),
    ("git_head", "short"),
])
def test_incomplete_or_wrong_version_cell_is_rejected(tmp_path, field, value):
    directory, manifest, _ = make_cell(tmp_path / MATRIX.cell_name(0), 30005)
    manifest[field] = value
    write_json(directory / "manifest.json", manifest)
    with pytest.raises(ValueError):
        MATRIX.validate_feedback_cell(directory, 30005)


def test_tampered_trace_or_plan_is_rejected(tmp_path):
    directory, manifest, _ = make_cell(tmp_path / MATRIX.cell_name(0), 30010)
    (directory / "availability-0.json").write_text("{}\n")
    with pytest.raises(ValueError):
        MATRIX.validate_feedback_cell(directory, 30010)
    write_json(directory / "availability-0.json",
               MATRIX.expected_availability(30010)[0])
    manifest = json.loads((directory / "manifest.json").read_text())
    plan = json.loads((directory / "task-plan.json").read_text())
    plan["tasks"][0]["class"] = "memory" if plan["tasks"][0]["class"] == "compute" else "compute"
    write_json(directory / "task-plan.json", plan)
    manifest["task_plan"]["sha256"] = digest(directory / "task-plan.json")
    write_json(directory / "manifest.json", manifest)
    with pytest.raises(ValueError):
        MATRIX.validate_feedback_cell(directory, 30010)


@pytest.mark.parametrize("mutation", ["schema", "manifest_digest", "denominator",
                                      "identity", "decision_count", "empty_count",
                                      "eligibility"])
def test_reanalysis_version_digest_denominator_and_counts(tmp_path, mutation):
    directory, manifest, receipt = make_cell(tmp_path / MATRIX.cell_name(0), 30003)
    if mutation == "schema":
        receipt["schema"] = "ndnsf-feedback-reanalysis-v1"
    elif mutation == "manifest_digest":
        receipt["manifest_sha256"] = "0" * 64
    elif mutation == "denominator":
        receipt["runs"][0]["outcomes"].pop()
    elif mutation == "identity":
        receipt["runs"][0]["outcomes"][1]["task"] = 1
    elif mutation == "decision_count":
        receipt["runs"][0]["diagnostics"]["decisions"][0]["candidates"] = True
    elif mutation == "empty_count":
        receipt["runs"][0]["diagnostics"]["empty_selections"] = 1
    elif mutation == "eligibility":
        receipt["runs"][0]["outcomes"][0]["a_eligible_at_arrival"] = not (
            receipt["runs"][0]["outcomes"][0]["a_eligible_at_arrival"])
    with pytest.raises(ValueError):
        MATRIX.validate_feedback_reanalysis(directory, manifest, 30003, receipt)


def test_restart_reuses_complete_block_and_never_reruns(tmp_path):
    seed = 30000
    directory, manifest, _ = make_cell(tmp_path / MATRIX.cell_name(0), seed)
    calls = []
    reused, started = MATRIX.ensure_feedback_cell(
        directory, seed, run=lambda archive, value: calls.append((archive, value)))
    assert reused == manifest and started is False and calls == []
    missing = tmp_path / MATRIX.cell_name(1)
    filled, started = MATRIX.ensure_feedback_cell(
        missing, 30005, run=lambda archive, value: make_cell(archive, value))
    assert started is True and filled["schema"] == MATRIX.FEEDBACK_CONTRACT["manifest_schema"]
    bad = tmp_path / MATRIX.cell_name(2)
    make_cell(bad, 30010)
    changed = json.loads((bad / "manifest.json").read_text())
    changed["schema"] = "ndnsf-feedback-ablation-v1"
    write_json(bad / "manifest.json", changed)
    with pytest.raises(RuntimeError, match="incomplete feedback cell"):
        MATRIX.ensure_feedback_cell(bad, 30010, run=lambda *args: calls.append(args))
    assert calls == []


def test_failures_stay_in_denominator_and_contrast_direction():
    all_tasks = set(range(1, 14))
    positive = ANALYSIS.summarize_receipts(
        [stats_block(30000, {"FEEDBACK": all_tasks,
                             "ACK_ALL_USER_FILTER": set(range(1, 12)),
                             "ACK_ALL": set(range(1, 11))})])
    main = positive["contrasts"]["FEEDBACK_minus_ACK_ALL_USER_FILTER"]["metrics"]
    assert main["success_rate_pp"]["blocks"] == [pytest.approx(100 * 2 / 13)]
    assert main["success_rate_pp"]["mean"] > 0
    assert positive["arms"]["FEEDBACK"]["tasks"] == 13
    assert positive["arms"]["ACK_ALL"]["successes"] == 10
    penalties = positive["blocks"][0]["arms"]["ACK_ALL"]["penalty_latency_ms"]
    assert penalties.count(2000.0) == 3
    assert positive["arms"]["ACK_ALL"]["failure_penalty_mean_ms"] == pytest.approx(
        (sum(100 + task for task in range(1, 11)) + 3 * 2000) / 13)
    assert positive["statistical_scale"]["planned_task_positions"] == 13
    assert positive["statistical_scale"]["arm_executions"] == 39
    negative = ANALYSIS.summarize_receipts(
        [stats_block(30000, {"FEEDBACK": set(range(1, 12)),
                             "ACK_ALL_USER_FILTER": all_tasks,
                             "ACK_ALL": all_tasks})])
    assert negative["contrasts"]["FEEDBACK_minus_ACK_ALL_USER_FILTER"][
        "metrics"]["success_rate_pp"]["mean"] < 0
    equal = ANALYSIS.summarize_receipts(
        [stats_block(30000, {"FEEDBACK": all_tasks,
                             "ACK_ALL_USER_FILTER": all_tasks,
                             "ACK_ALL": all_tasks})])
    assert equal["ceiling_effect"] is True
    assert equal["contrasts"]["FEEDBACK_minus_ACK_ALL_USER_FILTER"][
        "metrics"]["success_rate_pp"]["mean"] == 0


def test_statistical_scale_uses_all_twelve_blocks():
    blocks = [stats_block(30000, {}, index + 1) for index in range(12)]
    result = ANALYSIS.summarize_receipts(blocks)
    assert result["statistical_scale"] == {
        "blocks": 12, "planned_task_positions": 156, "arm_executions": 468,
        "tasks_per_block": 13, "bootstrap_seed": 30001, "bootstrap_samples": 10000,
        "independent_unit": "seed block carrying all three arms",
        "note": "planned tasks are not independent replicates"}
    for contrast in result["contrasts"].values():
        for metric in contrast["metrics"].values():
            assert len(metric["blocks"]) == 12
            assert metric["positive_blocks"] + metric["zero_blocks"] + \
                metric["negative_blocks"] == 12
            assert len(metric["block_bootstrap_95_ci"]) == 2


def test_matrix_runner_freezes_schema_and_receipts(tmp_path, monkeypatch):
    seed = 30000
    contract = dict(MATRIX.FEEDBACK_CONTRACT, seeds=[seed])
    monkeypatch.setattr(MATRIX, "FEEDBACK_CONTRACT", contract)

    def ensure(archive, value):
        _, manifest, _ = make_cell(archive, value)
        return manifest, True

    class Completed:
        returncode = 0
        stderr = ""

        def __init__(self, stdout):
            self.stdout = stdout

    def replay(command, **kwargs):
        archive = Path(command[-1])
        return Completed((archive / "reanalysis.json").read_text())

    monkeypatch.setattr(MATRIX, "ensure_feedback_cell", ensure)
    monkeypatch.setattr(MATRIX.subprocess, "run", replay)
    root = tmp_path / "matrix"
    MATRIX.run_feedback_matrix(root)
    freeze = json.loads((root / "freeze.json").read_text())
    assert freeze["schema"] == contract["schema"]
    assert freeze["contract"] == contract
    assert isinstance(freeze["provenance"], dict)
    assert (root / MATRIX.cell_name(0) / "reanalysis.json").is_file()


def test_feedback_summary_replays_stored_receipts(tmp_path, monkeypatch):
    root = tmp_path / "matrix"
    root.mkdir()
    provenance = {"fixture": "provenance"}
    write_json(root / "freeze.json",
               {"schema": MATRIX.FEEDBACK_CONTRACT["schema"],
                "contract": MATRIX.FEEDBACK_CONTRACT, "provenance": provenance})
    stored = {}
    for index, seed in enumerate(MATRIX.FEEDBACK_CONTRACT["seeds"]):
        archive = root / MATRIX.cell_name(index)
        archive.mkdir()
        (archive / "manifest.json").write_text("{}\n")
        stored[archive] = synthetic_receipt(seed)
        write_json(archive / "reanalysis.json", stored[archive])
    monkeypatch.setattr(ANALYSIS, "validate_feedback_cell", lambda archive, seed: {})
    monkeypatch.setattr(ANALYSIS, "frozen_provenance", lambda manifest: provenance)
    monkeypatch.setattr(ANALYSIS, "validate_feedback_reanalysis", lambda *args: None)
    replay = lambda archive: copy.deepcopy(stored[archive])
    result = ANALYSIS.feedback_summary(root, reanalyze_cell=replay)
    assert result["statistical_scale"]["blocks"] == 12
    assert result["freeze_sha256"] == digest(root / "freeze.json")
    archive = root / MATRIX.cell_name(0)
    write_json(archive / "reanalysis.json", synthetic_receipt(30011))
    with pytest.raises(ValueError, match="stored feedback reanalysis differs"):
        ANALYSIS.feedback_summary(root, reanalyze_cell=replay)


def test_expired_arrival_retains_denominator_and_environment(tmp_path):
    directory, manifest, receipt = make_cell(
        tmp_path / MATRIX.cell_name(0), 30000, {"FEEDBACK": set(range(1, 13))})
    run = receipt["runs"][0]
    run["attempts"] = 12
    run["diagnostics"]["decisions"].pop()
    run["diagnostics"]["ineligible_executions"] = 0
    MATRIX.validate_feedback_reanalysis(directory, manifest, 30000, receipt)
    assert ANALYSIS.block_arm(run)["success_rate"] == 12 / 13
    changed = dict(manifest, inherited_environment={"NDNSF_ACK_THREADS": digest_text("2")})
    assert MATRIX.frozen_provenance(manifest) != MATRIX.frozen_provenance(changed)


def test_relay_counts_each_observation_only_inside_half_open_window(tmp_path, monkeypatch):
    from types import SimpleNamespace
    analyzer = load("feedback_cell_analyzer", BENEFITS / "analyze_spec206.py")
    name = "sample-relay-any"
    pcap = tmp_path / (name + ".pcap")
    pcap.write_bytes(b"x" * 64)
    capture = {"interface": "any", "exit": 0, "drops": 0, "started_ns": 90,
               "stopped_ns": 120, "pcap": pcap.name}
    manifest = {"clock_anchor": {"mono_ns": 100, "wall_ns": 10**9},
                "capture": {name: capture}}
    run = {"id": "sample", "origin_ns": 100}
    frames = "0.999999999,100\n1.000000000,30\n1.000000009,50\n1.000000010,90\n"
    monkeypatch.setattr(analyzer.subprocess, "run",
                        lambda *args, **kwargs: SimpleNamespace(stdout=frames))
    traffic = analyzer.capture_bytes(tmp_path, manifest, run, 10)
    assert (traffic["ip_packets"], traffic["ip_bytes"]) == (2, 80)
    capture["drops"] = 1
    with pytest.raises(ValueError, match="incomplete relay capture"):
        analyzer.capture_bytes(tmp_path, manifest, run, 10)


def test_pin_only_the_controller_and_require_peer_readback(tmp_path, monkeypatch):
    import run_dynamic as runner

    controller = "/example/hello/controller"
    leaf = tmp_path / "leaf-6-ecdsa.cert"
    leaf.write_bytes(b"RUNEU0E=")
    for name in ["leaf-0-ecdsa.cert", "leaf-6.cert"]:
        (tmp_path / name).write_bytes(b"UlNB")
    owners = {leaf.name: controller, "leaf-0-ecdsa.cert": "/example/hello/user"}
    monkeypatch.setattr(runner, "certificate_info", lambda p: {"identity": owners[p.name]})
    installed = {}

    def ndnsec(home, args):
        if args[0] == "cert-install":
            assert args[1:] == ["-I", "-f", str(leaf)]
            installed[home.name] = leaf.read_bytes()
        else:
            assert args == ["cert-dump", "-i", controller]
            return installed[home.name]

    monkeypatch.setattr(runner, "ndnsec", ndnsec)
    assert runner.pin_feedback_controller(tmp_path) == leaf
    assert sorted(installed) == ["drone1", "drone2", "gs"]
    monkeypatch.setattr(runner, "ndnsec", lambda home, args: b"UlNB")
    with pytest.raises(RuntimeError, match="signer mismatch"):
        runner.pin_feedback_controller(tmp_path)
    owners["leaf-0-ecdsa.cert"] = controller
    with pytest.raises(RuntimeError, match="ambiguous"):
        runner.pin_feedback_controller(tmp_path)
