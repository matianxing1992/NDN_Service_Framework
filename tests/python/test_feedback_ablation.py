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

    def ensure(archive, value, *, contract):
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
    monkeypatch.setattr(ANALYSIS, "validate_feedback_cell", lambda archive, seed, *, contract: {})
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


@pytest.mark.parametrize("fast", [False, True])
def test_window_order_and_per_visit_inputs(fast):
    import run_dynamic as actor
    contract = MATRIX.window_contract(fast)
    orders = ["abdc", "bcad", "cdba", "dacb"]
    expected = orders + ([s[::-1] for s in orders] if fast else orders)
    keys = dict(zip("abcd", ("F250", "U250", "F175", "U175")))
    assert contract["orders"] == [[keys[c] for c in order] for order in expected]
    base = 30200 if fast else 30100
    assert contract["seeds"] == [base + n for n in [0, 5, 2, 7, 4, 1, 6, 3]]
    with pytest.raises(ValueError):
        actor.window_order(base + 100, contract["profile"])
    for seed in contract["seeds"]:
        tasks = MATRIX.planned_tasks(seed, contract)
        if fast:
            assert tasks == MATRIX.planned_tasks(seed)
            assert MATRIX.expected_availability(seed, contract) == MATRIX.expected_availability(seed)
            continue
        assert [t["class"] for t in tasks] == ["compute"] + ["memory"] * 12
        a, b = MATRIX.expected_availability(seed, contract)
        assert a["changes"] == [{"offset_ms": 0, "available": True}]
        trace = b["changes"]
        states = "H" + ("LHHL" if seed < 30104 else "HLLH") * 3
        for task, state in zip(tasks, states, strict=True):
            for offset in (task["arrival_ms"], task["arrival_ms"] + 1999):
                full = next(c["available"] for c in reversed(trace) if c["offset_ms"] <= offset)
                assert full is (state == "H")


def test_window_cost_only_uses_the_first_attempt():
    import analyze_spec206 as single
    tasks = MATRIX.planned_tasks(30100, MATRIX.window_contract())
    outcomes = [{"task": i} for i in range(1, 14)]
    rows = []
    for task in (1, 2, 3):
        begin = tasks[task - 1]["arrival_ms"] * 1000000 + 1000000
        rows.extend([
            dict(event="attempt_submitted", sequence=task, attempt=1, begin_ns=begin,
                 request_id=str(task), effective_ack_ms=250 if task == 1 else 175),
            dict(event="ack_lifecycle", state="REQUEST_PUBLISHED", request_id=str(task),
                 mono_ns=begin + 1000000)])
    rows.extend([
        dict(event="ack_selection", sequence=1, attempt=1, selected="", mono_ns=90000000),
        dict(event="ack_selection", sequence=1, attempt=2, selected="A", mono_ns=180000000),
        dict(event="ack_selection", sequence=3, attempt=1, selected="", mono_ns=11400000000)])
    single.window_measurements(rows, outcomes, 0, tasks)
    first = [r["first"] for r in outcomes]
    assert first[0]["after_publish_ms"] == 88 and first[0]["callback_cost_ms"] == 90
    assert first[0]["after_match_ms"] is None
    assert [r["status"] for r in first[:4]] == ["empty", "absent", "late", "unsubmitted"]
    assert all(r["callback_cost_ms"] == 2000 for r in first[1:])


def window_block(contract, seed, index):
    runs = {}
    tasks = MATRIX.planned_tasks(seed, contract)
    for cell in MATRIX.treatment_order(seed, contract):
        arm = "FEEDBACK" if cell[0] == "F" else "ACK_ALL_USER_FILTER"
        run = synthetic_run(seed, arm, set(range(1, 14)))
        run.update(cell=cell, ack_ms=int(cell[1:]), run_id=f"b{seed}-d0-p4700-{cell}")
        for row, task in zip(run["outcomes"], tasks, strict=True):
            row["class"] = task["class"]
            row["first"] = {"callback_cost_ms": 100, "status": "selected"}
        runs[cell] = run
    return {"index": index, "seed": seed, "archive": MATRIX.cell_name(index - 1, contract["profile"]),
            "manifest_sha256": digest_text("manifest"), "reanalysis_sha256": digest_text("receipt"),
            "runs": runs}


def test_window_interaction_sign_and_roster():
    contract = MATRIX.window_contract()
    blocks = [window_block(contract, seed, i) for i, seed in enumerate(contract["seeds"], 1)]
    for block in blocks:
        seed, runs = block["seed"], block["runs"]
        low = (2, 5, 6, 9, 10, 13) if seed < 30104 else (3, 4, 7, 8, 11, 12)
        for row in runs["F250"]["outcomes"]:
            if row["task"] in low:
                row["first"]["callback_cost_ms"] = 250
        assert ANALYSIS.window_interaction(seed, runs)["interaction_ms"] == 150
        flipped = dict(runs, F250=runs["U250"], U250=runs["F250"])
        assert ANALYSIS.window_interaction(seed, flipped)["interaction_ms"] == -150
        both = dict(runs, U250=runs["F250"])
        assert ANALYSIS.window_interaction(seed, both)["interaction_ms"] == 0
    summary = ANALYSIS.summarize_receipts(blocks, contract)
    assert summary["statistical_scale"]["arm_executions"] == 416
    assert summary["interaction_ms"]["block_bootstrap_95_ci"] == [150, 150]
    del blocks[-1]["runs"]["U250"]
    with pytest.raises(ValueError, match="roster"):
        ANALYSIS.summarize_receipts(blocks, contract)


def test_fast_window_qualification_keeps_failed_task_and_traffic_cost():
    contract = MATRIX.window_contract(True)
    blocks = [window_block(contract, seed, i) for i, seed in enumerate(contract["seeds"], 1)]
    for block in blocks:
        for row in block["runs"]["F175"]["outcomes"]:
            row["latency_ms"] -= 40
        block["runs"]["F175"]["traffic"]["ip_bytes"] -= 20
    summary = ANALYSIS.summarize_receipts(blocks, contract)
    assert all(summary["engineering_criteria"].values())
    run = blocks[-1]["runs"]["F175"]
    run["outcomes"][0]["success"] = False
    run["successes"] -= 1
    summary = ANALYSIS.summarize_receipts(blocks, contract)
    assert summary["arms"]["F175"]["successes"] == 103
    assert summary["blocks"][-1]["arms"]["F175"]["penalty_latency_ms"][0] == 2000
    assert not summary["engineering_criteria"]["no_fewer_successes"]


@pytest.mark.parametrize("fast", [False, True])
def test_window_archive_binds_cells_to_receipts_and_budgets(tmp_path, fast):
    contract = MATRIX.window_contract(fast)
    seed = contract["seeds"][0]
    directory, manifest, receipt = make_cell(tmp_path / "block", seed)
    plan = json.loads((directory / "task-plan.json").read_text())
    plan["tasks"] = MATRIX.planned_tasks(seed, contract)
    write_json(directory / "task-plan.json", plan)
    manifest["task_plan"]["sha256"] = digest(directory / "task-plan.json")
    manifest["availability_trace"]["profile"] = contract["profile"]
    for index, trace in enumerate(MATRIX.expected_availability(seed, contract)):
        path = directory / f"availability-{index}.json"
        write_json(path, trace)
        manifest["availability_trace"]["files"][index]["sha256"] = digest(path)
    manifest.pop("ack_ms")
    manifest.update(schema=contract["manifest_schema"], arm_order=contract["orders"][0])
    old = {run["arm"]: run for run in manifest["runs"]}
    manifest["runs"] = []
    runs = window_block(contract, seed, 1)["runs"]
    for cell in manifest["arm_order"]:
        run = runs[cell]
        label = run["run_id"]
        manifest["runs"].append(dict(old[run["arm"]], id=label, cell=cell,
                                     ack_ms=run["ack_ms"], session="s-" + label, group="g-" + label))
        path = directory / (label + "-relay-any.pcap")
        path.write_bytes(label.encode())
        run["traffic"]["pcap_sha256"] = digest(path)
        for row in run["outcomes"]:
            row["a_eligible_at_arrival"] = not fast or row["a_eligible_at_arrival"]
    write_json(directory / "manifest.json", manifest)
    receipt.update(schema=contract["reanalysis_schema"], runs=[runs[k] for k in manifest["arm_order"]],
                   manifest_sha256=digest(directory / "manifest.json"),
                   plan_sha256=manifest["task_plan"]["sha256"])
    MATRIX.validate_feedback_cell(directory, seed, contract=contract)
    MATRIX.validate_feedback_reanalysis(directory, manifest, seed, receipt, contract)
    with pytest.raises(ValueError, match="per treatment"):
        MATRIX.validate_feedback_cell(directory, seed, dict(manifest, ack_ms=250), contract=contract)
    manifest["runs"][0]["ack_ms"] = 175
    with pytest.raises(ValueError, match="window policy"):
        MATRIX.validate_feedback_cell(directory, seed, manifest, contract=contract)
    with pytest.raises(ValueError, match="treatment mismatch"):
        MATRIX.validate_feedback_reanalysis(directory, manifest, seed, receipt, contract)


@pytest.mark.parametrize("extra", [["--window-fast"], ["--feedback-window", "--feedback-v2"]])
def test_reject_mixed_window_options_before_launch(tmp_path, monkeypatch, extra):
    monkeypatch.setattr(sys, "argv", ["matrix", "--output-root", str(tmp_path / "out"), *extra])
    with pytest.raises(SystemExit) as failure:
        MATRIX.main()
    assert failure.value.code == 2 and not (tmp_path / "out").exists()


def test_best_pair_keeps_both_caps_and_does_not_expand_historical_matrix():
    import run_dynamic as actor
    assert actor.window_order(30400, "window-crossing", True) == ["F250", "F250best"]
    assert actor.window_order(30401, "window-crossing", True) == ["F250best", "F250"]
    assert actor.window_cell("F250best") == actor.window_cell("F250") == ("FEEDBACK", 250)
    assert "F250best" not in actor.WINDOW_CELLS
    with pytest.raises(ValueError, match="crossing"):
        actor.window_order(30200, "fast", True)
    with pytest.raises(ValueError, match="crossing"):
        actor.window_order(30300, "window-crossing", True)


def test_window_crossing_rotation_and_eligibility():
    import run_dynamic as actor
    orders = []
    for seed in range(30400, 30412):
        order = actor.window_order(seed, "window-crossing")
        orders.append(order)
        assert set(order) == {"F175", "F250", "U175", "U250"}
        traces = actor.availability_traces("window-crossing", 60000, seed)
        for actor_id, trace in enumerate(traces):
            expected = [{"offset_ms": 0, "available": True}]
            for task in range(2, 14):
                full = actor_id == (task + seed) % 2
                if full != expected[-1]["available"]:
                    expected.append({"offset_ms": (task - 1) * 4700 - 1000, "available": full})
            assert trace["changes"] == expected
    for column in zip(*orders, strict=True):
        assert Counter(column) == dict.fromkeys(orders[0], 3)
    assert actor.window_order(30399, "window-crossing") == orders[0]
    assert actor.availability_traces("window-crossing", 60000, 30399) == (
        actor.availability_traces("window-crossing", 60000, 30400))
    for seed in (30300, 30398, 30412):
        with pytest.raises(ValueError, match="crossing"):
            actor.window_order(seed, "window-crossing")
        with pytest.raises(ValueError, match="crossing"):
            actor.availability_traces("window-crossing", 60000, seed)
    with pytest.raises(ValueError, match="crossing"):
        actor.availability_traces("window-crossing", 3000, 30400)


def test_shortage_schedule_and_shared_states():
    import run_dynamic as actor
    assert actor.window_order(30300, "shortage") == ["F250", "U250", "U175", "F175"]
    traces = actor.availability_traces("shortage", 60000, 30300)
    assert [trace["producer"] for trace in traces] == [
        "/example/hello/provider/A", "/example/hello/provider/B"]
    assert traces[0]["changes"] == traces[1]["changes"]
    delays = (0, 850, 1500, 2300)
    expected = []
    for index in range(1, 13):
        delay = delays[((index - 1) % 4 + (index - 1) // 4) % 4]
        if delay:
            expected.extend([
                {"offset_ms": index * 4700 - 400, "available": False},
                {"offset_ms": index * 4700 + delay, "available": True}])
    assert traces[0]["changes"] == [{"offset_ms": 0, "available": True}, *expected]


def test_shortage_profile_and_seed_are_single_opt_in():
    import run_dynamic as actor
    with pytest.raises(ValueError, match="shortage"):
        actor.window_order(30301, "shortage")
    with pytest.raises(ValueError, match="shortage"):
        actor.window_order(30200, "shortage")
    with pytest.raises(ValueError, match="shortage"):
        actor.availability_traces("shortage", 60000, 30301)
    with pytest.raises(ValueError, match="shortage"):
        actor.availability_traces("shortage", 3000, 30300)
    # Old window profiles keep their original seed boundaries and orders.
    assert actor.window_order(30200, "fast") == ["F250", "U250", "U175", "F175"]
    assert actor.window_order(30100, "window-paired") == ["F250", "U250", "U175", "F175"]
    with pytest.raises(ValueError):
        actor.window_order(30208, "fast")
    with pytest.raises(ValueError):
        actor.availability_traces("window-paired", 60000, 30108)


def test_shortage_arrival_eligibility_requires_full_state():
    import analyze_spec206 as single
    changes = [{"offset_ms": 0, "available": True},
               {"offset_ms": 4300, "available": False},
               {"offset_ms": 5550, "available": True}]
    compute = {"arrival_ms": 4700, "class": "compute"}
    memory = {"arrival_ms": 4700, "class": "memory"}
    assert not single.arrival_eligibility(compute, changes, True)
    assert not single.arrival_eligibility(memory, changes, True)
    assert single.arrival_eligibility(memory, changes, False)
    assert single.arrival_eligibility({"arrival_ms": 0, "class": "compute"},
                                      changes, True)


def test_reserve_last_retry_is_window_only():
    import argparse
    import run_dynamic as actor

    parser = argparse.ArgumentParser()
    with pytest.raises(SystemExit):
        actor.validate_retry_policy(
            argparse.Namespace(reserve_last_retry=True, feedback_window=False), parser)
    actor.validate_retry_policy(
        argparse.Namespace(reserve_last_retry=True, feedback_window=True), parser)
    actor.validate_retry_policy(
        argparse.Namespace(reserve_last_retry=False, feedback_window=False), parser)


def test_retry_policy_binds_schema_strategy_and_user_flags():
    import analyze_spec206 as single
    import run_dynamic as actor

    reserve = actor.RESERVE_RETRY_POLICY
    default = actor.RETRY_POLICY
    assert single.feedback_retry_policy(
        {"schema": actor.WINDOW_SCHEMA, "retry_policy": reserve}) == reserve
    assert single.feedback_retry_policy(
        {"schema": actor.WINDOW_SCHEMA, "retry_policy": default}) == default
    assert single.feedback_retry_policy(
        {"schema": actor.FEEDBACK_SCHEMA, "retry_policy": default}) == default
    with pytest.raises(ValueError, match="outside feedback window"):
        single.feedback_retry_policy(
            {"schema": actor.FEEDBACK_SCHEMA, "retry_policy": reserve})
    with pytest.raises(ValueError, match="wrong feedback retry policy"):
        single.feedback_retry_policy(
            {"schema": actor.WINDOW_SCHEMA, "retry_policy": "legacy"})
    single.validate_user_retry_flags({"--reserve-last-retry": "1"}, reserve)
    single.validate_user_retry_flags({}, default)
    with pytest.raises(ValueError, match="option mismatch"):
        single.validate_user_retry_flags({}, reserve)
    with pytest.raises(ValueError, match="option mismatch"):
        single.validate_user_retry_flags({"--reserve-last-retry": "1"}, default)


def reserved_retry_records(third_begin, second_settled):
    records = []
    for i, (begin, end) in enumerate(((100_000_000, 700_000_000),
                                      (second_settled - 600_000_000, second_settled),
                                      (third_begin, third_begin + 50_000_000)), 1):
        key = dict(sequence=1, attempt=i, request_id=f"/request/{i}")
        records.append(dict(key, event="attempt_submitted", begin_ns=begin))
        records.append(dict(key, event="ack_selection", selected="" if i < 3 else "/A"))
        records.append(dict(key, event="attempt_settled", settled_ns=end,
                            reason="empty" if i < 3 else "success"))
    return records


def test_reserved_retry_waits_half_the_remaining_hold():
    import analyze_spec206 as single

    tasks = [{"task": 1, "arrival_ms": 0}]
    # The second empty settlement at 1.3 s leaves 700 ms; waiting 350 ms still
    # leaves a full 250 ms ACK window for the reserved third attempt.
    single.validate_reserve_retry(
        reserved_retry_records(1_650_000_000, 1_300_000_000), tasks, 0, 250)
    with pytest.raises(ValueError, match="half remaining hold"):
        single.validate_reserve_retry(
            reserved_retry_records(1_649_999_999, 1_300_000_000), tasks, 0, 250)
    # Fewer than two full windows remain: the old immediate retry is correct.
    single.validate_reserve_retry(
        reserved_retry_records(1_900_000_000, 1_900_000_000), tasks, 0, 250)
    # A prior explicit decline is not an empty settlement, so no hold applies.
    after_decline = reserved_retry_records(1_300_000_000, 1_300_000_000)
    for row in after_decline:
        if row["event"] == "attempt_settled" and row["attempt"] == 1:
            row["reason"] = "declined"
        if row["event"] == "ack_selection" and row["attempt"] == 1:
            row["selected"] = "/B"
    single.validate_reserve_retry(after_decline, tasks, 0, 250)


@pytest.mark.parametrize("fault", ["early", "missing", "duplicate", "identity", "selected"])
def test_reserved_retry_requires_both_original_empty_decisions(fault):
    import analyze_spec206 as single

    records = reserved_retry_records(1_650_000_000, 1_300_000_000)
    if fault == "early":
        records[5]["settled_ns"] -= 1
    elif fault == "missing":
        records.pop(1)
    elif fault == "duplicate":
        records.append(records[2])
    elif fault == "identity":
        records[5]["request_id"] = "/other"
    else:
        records[1]["selected"] = "/B"
    with pytest.raises(ValueError):
        single.validate_reserve_retry(records, [{"task": 1, "arrival_ms": 0}], 0, 250)
