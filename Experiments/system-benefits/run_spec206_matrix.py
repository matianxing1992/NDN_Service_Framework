#!/usr/bin/env python3
"""Run the frozen, sequential Spec206 comparison using maintained actors."""

import argparse
import fcntl
import hashlib
import json
import math
from pathlib import Path
import subprocess
import sys


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
CONTRACT = {
    "schema": "ndnsf-spec206-formal-matrix-v2",
    "seeds": [20621, 20622, 20623, 20624, 20625],
    "conditions": [
        {"name": "stable", "condition": "stable", "profile": "legacy"},
        {"name": "offline-slow", "condition": "offline", "profile": "slow"},
        {"name": "offline-fast", "condition": "offline", "profile": "fast"},
        {"name": "busy-fast", "condition": "busy", "profile": "fast"},
    ],
    "window_ms": 60000,
    "period_ms": 4700,
    "baseline_attempt_ms": 250,
    "logical_deadline_ms": 2000,
    "arm_rotation": "seed modulo three over SOLICIT, NSC, GRPC",
    "analysis": "paired blocks; all planned tasks; duplicate/late execution incorrect; gross relay IP bytes",
}

FEEDBACK_CONTRACT = {
    "schema": "ndnsf-feedback-matrix-v2",
    "manifest_schema": "ndnsf-feedback-ablation-v2",
    "reanalysis_schema": "ndnsf-feedback-reanalysis-v2",
    "summary_schema": "ndnsf-feedback-matrix-summary-v2",
    "seeds": [30000, 30005, 30010, 30003, 30004, 30009,
              30002, 30007, 30008, 30001, 30006, 30011],
    "arms": ["FEEDBACK", "ACK_ALL_USER_FILTER", "ACK_ALL"],
    "condition": "task-busy",
    "profile": "fast",
    "window_ms": 60000,
    "period_ms": 4700,
    "dwell_ms": 0,
    "handler_ms": 5,
    "logical_deadline_ms": 2000,
    "max_attempts": 3,
    "attempt_ms": 600,
    "ack_ms": 250,
    "settling_idle_ms": 10000,
    "retry_policy": "exclude-confirmed-decline-v1",
    "post_selection_wait": True,
    "tasks_per_block": 13,
    "blocks": 12,
    "planned_task_positions": 156,
    "arm_executions": 468,
    "bootstrap_seed": 30001,
    "bootstrap_samples": 10000,
    "interval_percentiles": [2.5, 97.5],
    "rotation": "p=seed%4; p in {0,3}: [FEEDBACK,ACK_ALL_USER_FILTER,ACK_ALL] "
                "else [FEEDBACK,ACK_ALL,ACK_ALL_USER_FILTER]; rotate left "
                "k=(seed//4)%3",
    "analysis": "F-U primary; paired (seed, sequence); fixed 13-task denominator; "
                "failures retained; block bootstrap over 12 seeds",
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def write_json(path, value):
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(value, sort_keys=True, indent=2) + "\n")
    temporary.replace(path)


def cell_name(index, profile="fast"):
    return f"block-{index + 1:02d}-task-busy-{profile}"


def window_contract(fast=False):
    """Freeze the diagnostic and the independent fast workload in separate archives."""
    from run_dynamic import WINDOW_CELLS, WINDOW_SCHEMA, WINDOW_OFFSETS, window_order
    base = 30200 if fast else 30100
    seeds = [base + k for k in WINDOW_OFFSETS]
    profile = "fast" if fast else "window-paired"
    contract = {k: FEEDBACK_CONTRACT[k] for k in (
        "condition", "window_ms", "period_ms", "dwell_ms", "handler_ms",
        "logical_deadline_ms", "max_attempts", "attempt_ms", "settling_idle_ms",
        "retry_policy", "post_selection_wait", "tasks_per_block",
        "bootstrap_samples", "interval_percentiles")}
    contract.update(
        schema="ndnsf-feedback-window-matrix-v1", manifest_schema=WINDOW_SCHEMA,
        reanalysis_schema="ndnsf-feedback-window-reanalysis-v1",
        summary_schema="ndnsf-feedback-window-summary-v1", profile=profile,
        seeds=seeds, blocks=8, arms=list(WINDOW_CELLS), first_task_ack_ms=250,
        planned_task_positions=104, arm_executions=416, bootstrap_seed=base + 1,
        orders=[window_order(seed, profile) for seed in seeds],
        inputs=("fast complementary traces, original task phases" if fast else
                "compute then 12 memory visits, A full, B LHHL x3 or HLLH x3"),
        analysis=("F175 minus F250 deadline-penalized terminal ms, all 13 tasks" if fast else
                  "first callback cost (2000 if absent), (F250-F175)-(U250-U175), L minus H"))
    return contract


def treatment_order(seed, contract):
    if "orders" in contract:
        return contract["orders"][contract["seeds"].index(seed)]
    return feedback_order(seed)


def feedback_order(seed):
    arms = list(FEEDBACK_CONTRACT["arms"])
    if seed % 4 in (1, 2):
        arms[1:] = reversed(arms[1:])
    offset = (seed // 4) % 3
    return arms[offset:] + arms[:offset]


def planned_tasks(seed, contract=FEEDBACK_CONTRACT):
    classes = ("compute", "compute", "memory", "memory")
    return [{"task": index + 1, "arrival_ms": offset,
             "class": (("memory" if index else "compute") if contract["profile"] == "window-paired"
                       else classes[(index + seed) % 4])}
            for index, offset in enumerate(range(0, contract["window_ms"],
                                                contract["period_ms"]))]


def expected_availability(seed, contract=FEEDBACK_CONTRACT):
    if str(HERE) not in sys.path:
        sys.path.insert(0, str(HERE))
    from run_dynamic import availability_traces
    return availability_traces(contract["profile"], contract["window_ms"], seed)


def frozen_provenance(manifest):
    fields = ("git_head", "tracked_diff_sha256", "source_sha256", "binaries",
              "libraries", "configuration", "ndn_certificates")
    provenance = {field: manifest[field] for field in fields}
    provenance["inherited_environment"] = manifest["inherited_environment"]
    provenance["analyzer_sha256"] = sha256(HERE / "analyze_spec206.py")
    provenance["matrix_analyzer_sha256"] = sha256(REPO / "scripts/analyze-spec206-matrix.py")
    return provenance


def validate_feedback_cell(directory, seed, manifest=None, *, contract=FEEDBACK_CONTRACT):
    """Validate one complete block without trusting its reanalysis receipt."""
    directory = Path(directory)
    window = "orders" in contract
    manifest_path = directory / "manifest.json"
    require(manifest_path.is_file(), "missing feedback manifest")
    manifest = json.loads(manifest_path.read_text()) if manifest is None else manifest
    require(manifest.get("schema") == contract["manifest_schema"],
            "wrong feedback manifest schema")
    require(manifest.get("status") == "RUN_COMPLETE", "feedback block incomplete")
    require(manifest.get("seed") == seed, "wrong feedback seed")
    require(isinstance(manifest.get("inherited_environment"), dict),
            "missing feedback environment")
    require(manifest.get("condition") == contract["condition"],
            "wrong feedback condition")
    require(manifest.get("retry_policy") == contract["retry_policy"],
            "wrong feedback retry policy")
    require(manifest.get("post_selection_wait") is True,
            "post-selection wait disabled")
    require(manifest.get("recovery_condition") == "prepared",
            "wrong feedback recovery condition")
    require(manifest.get("force_unavailable") is False,
            "feedback block forced unavailable")
    require(manifest.get("record_oracle", {}).get("qualified") is True,
            "feedback block lacks qualified native receipts")
    require(not manifest.get("first_failure") and not manifest.get("cleanup_errors"),
            "feedback block retained a failure or cleanup error")
    require(all(manifest.get(key) is True for key in
                ("writer_released", "network_stopped", "workspace_unlocked")),
            "feedback block did not release its resources")
    if window:
        require("ack_ms" not in manifest, "window budget must be per treatment")
    else:
        require(manifest.get("ack_ms") == contract["ack_ms"], "feedback budget changed: ack_ms")
    for key in ("window_ms", "period_ms", "dwell_ms", "handler_ms",
                "logical_deadline_ms", "max_attempts", "attempt_ms",
                "settling_idle_ms"):
        require(manifest.get(key) == contract[key],
                "feedback budget changed: " + key)

    plan_path = directory / "task-plan.json"
    require(plan_path.is_file(), "missing feedback task plan")
    reference = manifest.get("task_plan", {})
    require(reference.get("file") == plan_path.name
            and reference.get("sha256") == sha256(plan_path),
            "feedback task plan digest mismatch")
    plan = json.loads(plan_path.read_text())
    require(plan.get("version") == 1
            and plan.get("window_ms") == contract["window_ms"]
            and plan.get("period_ms") == contract["period_ms"],
            "feedback task plan budget mismatch")
    require(plan.get("tasks") == planned_tasks(seed, contract),
            "feedback task plan differs from the frozen schedule")

    reference = manifest.get("availability_trace", {})
    require(reference.get("profile") == contract["profile"],
            "wrong feedback availability profile")
    traces = expected_availability(seed, contract)
    references = reference.get("files", [])
    require(len(references) == len(traces) == 2,
            "wrong feedback availability trace count")
    for index, (row, trace) in enumerate(zip(references, traces)):
        path = directory / f"availability-{index}.json"
        require(path.is_file() and row.get("file") == path.name
                and row.get("producer") == trace["producer"]
                and row.get("sha256") == sha256(path)
                and json.loads(path.read_text()) == trace,
                "feedback availability trace mismatch: " + path.name)

    tag = "cell" if window else "arm"
    expected = treatment_order(seed, contract)
    runs = manifest.get("runs", [])
    require(manifest.get("arm_order") == expected and len(runs) == len(expected)
            and [run.get(tag) for run in runs] == expected,
            "feedback arm order or roster mismatch")
    for run in runs:
        arm = run["arm"]
        if window:
            from run_dynamic import WINDOW_CELLS
            require(WINDOW_CELLS[run["cell"]] == (arm, run.get("ack_ms")),
                    "unexpected window policy or duration")
        require(run.get("id") == f"b{seed}-d0-p4700-{run[tag]}"
                and run.get("user_exit") == 0,
                "feedback run identity mismatch")
        require(run.get("ack_all") is (arm != "FEEDBACK"),
                "wrong Provider ACK policy")
        require(run.get("exclude_declined") is True,
                "decline exclusion disabled")
        require(run.get("filter_resources") is (arm != "ACK_ALL"),
                "wrong User resource filter")
        require(run.get("record_oracle", {}).get("result", {}).get("qualified") is True,
                "unqualified feedback native receipt")
    require(len({run.get("session") for run in runs}) == len(runs),
            "reused feedback session")
    require(len({run.get("group") for run in runs}) == len(runs),
            "reused feedback group")

    for field in ("git_head", "tracked_diff_sha256", "source_sha256", "binaries",
                  "libraries", "configuration", "ndn_certificates"):
        require(field in manifest, "missing feedback provenance: " + field)
    require(isinstance(manifest["git_head"], str)
            and len(manifest["git_head"]) == 40, "invalid feedback git head")
    require(isinstance(manifest["tracked_diff_sha256"], str)
            and len(manifest["tracked_diff_sha256"]) == 64,
            "invalid feedback tracked diff")
    for field in ("source_sha256", "binaries", "libraries", "configuration",
                  "ndn_certificates"):
        value = manifest[field]
        require(isinstance(value, dict) and value,
                "empty feedback provenance: " + field)
        require(all(isinstance(key, str) and isinstance(item, str) and len(item) == 64
                    for key, item in value.items()),
                "invalid feedback digest: " + field)
    require({"run_spec206_matrix.py", "analyze-spec206-matrix.py"}
            <= set(manifest["source_sha256"]),
            "feedback source set omits matrix scripts")
    require("/usr/local/bin/ndnsf-dynamic-oracle" in manifest["binaries"],
            "feedback binary set omits the native oracle")
    require("root.cert" in manifest["ndn_certificates"],
            "feedback certificate set omits the root")
    return manifest


def validate_feedback_reanalysis(directory, manifest, seed, analyzed, contract=FEEDBACK_CONTRACT):
    """Validate the reanalysis contract consumed by the matrix summarizer."""
    directory = Path(directory)
    window = "orders" in contract
    require(analyzed.get("schema") == contract["reanalysis_schema"],
            "wrong feedback reanalysis schema")
    require(analyzed.get("manifest_sha256") == sha256(directory / "manifest.json"),
            "reanalysis manifest digest mismatch")
    require(analyzed.get("plan_sha256") == sha256(directory / "task-plan.json"),
            "reanalysis task plan digest mismatch")
    require(analyzed.get("analyzer_sha256") == sha256(HERE / "analyze_spec206.py"),
            "reanalysis analyzer digest mismatch")
    require(analyzed.get("purpose") == "qualification",
            "wrong reanalysis purpose")
    tag = "cell" if window else "arm"
    expected = treatment_order(seed, contract)
    runs = analyzed.get("runs", [])
    require(len(runs) == len(expected)
            and [run.get(tag) for run in runs] == expected,
            "reanalysis arm order or roster mismatch")
    tasks = planned_tasks(seed, contract)
    trace = expected_availability(seed, contract)[0]["changes"]
    manifest_runs = {run[tag]: run for run in manifest["runs"]}
    for run in runs:
        recorded = manifest_runs[run[tag]]
        if window:
            require(run.get("arm") == recorded["arm"] and run.get("ack_ms") == recorded["ack_ms"],
                    "window reanalysis treatment mismatch")
        label = recorded["id"]
        require(run.get("run_id") == label
                and run.get("condition") == contract["condition"],
                "reanalysis run identity mismatch")
        require(run.get("tasks") == len(tasks),
                "reanalysis task denominator mismatch")
        outcomes = run.get("outcomes", [])
        require(len(outcomes) == len(tasks),
                "reanalysis outcome denominator mismatch")
        by_task = {row.get("task"): row for row in outcomes}
        require(all(type(row.get("task")) is int for row in outcomes)
                and set(by_task) == set(range(1, len(tasks) + 1)),
                "reanalysis outcome identity mismatch")
        require(sum(row.get("success") is True for row in outcomes) == run.get("successes"),
                "reanalysis success count mismatch")
        require(sum(row.get("client_success") is True for row in outcomes)
                == run.get("client_successes"),
                "reanalysis client success count mismatch")
        require(type(run.get("attempts")) is int
                and run["client_successes"] <= run["attempts"] <= len(tasks) * contract["max_attempts"],
                "reanalysis attempt denominator mismatch")
        for row in outcomes:
            task = tasks[row["task"] - 1]
            require(row.get("class") == task["class"],
                    "reanalysis task class mismatch")
            eligible = task["class"] == "memory" or next(
                change["available"] for change in reversed(trace)
                if change["offset_ms"] <= task["arrival_ms"])
            require(type(row.get("a_eligible_at_arrival")) is bool
                    and row["a_eligible_at_arrival"] is eligible,
                    "reanalysis arrival eligibility mismatch")
            require(type(row.get("success")) is bool,
                    "reanalysis success flag is not boolean")
            if window:
                first = row["first"]
                cost = first["callback_cost_ms"]
                require(type(cost) in (float, int) and 0 <= cost <= 2000
                        and first["status"] in ("selected", "empty", "absent", "unsubmitted", "late")
                        and ((cost < 2000) == (first["status"] in ("selected", "empty"))),
                        "invalid first callback cost")
            latency = row.get("latency_ms")
            require(type(latency) in (int, float) and math.isfinite(latency),
                    "reanalysis latency is not finite")
        diagnostics = run.get("diagnostics")
        require(isinstance(diagnostics, dict), "missing feedback diagnostics")
        for key in ("explicit_declines", "eligible_executions", "empty_selections",
                    "absent_selections"):
            require(type(diagnostics.get(key)) is int and diagnostics[key] >= 0,
                    "invalid feedback diagnostic count: " + key)
        decisions = diagnostics.get("decisions")
        require(isinstance(decisions, list) and len(decisions) == run["attempts"],
                "feedback decision count differs from attempts")
        for row in decisions:
            require(row.get("decision") in ("selected", "empty", "absent"),
                    "invalid feedback decision")
            for key in ("candidates", "resource_eligible", "remaining"):
                if row["decision"] == "absent":
                    require(row.get(key) is None,
                            "absent feedback decision invented " + key)
                else:
                    require(type(row.get(key)) is int and row[key] >= 0,
                            "feedback decision count is not a non-negative integer: "
                            + key)
        require(sum(row["decision"] == "empty" for row in decisions)
                == diagnostics["empty_selections"],
                "feedback empty selection count mismatch")
        require(sum(row["decision"] == "absent" for row in decisions)
                == diagnostics["absent_selections"],
                "feedback absent selection count mismatch")
        require(diagnostics["explicit_declines"] <= run["attempts"],
                "feedback decline count exceeds attempts")
        require(type(run.get("duplicate_executions")) is int
                and type(run.get("late_executions")) is int,
                "feedback execution counters are not integers")
        traffic = run.get("traffic", {})
        require(type(traffic.get("ip_bytes")) is int and traffic["ip_bytes"] >= 0
                and type(traffic.get("ip_packets")) is int and traffic["ip_packets"] > 0,
                "invalid feedback traffic")
        capture = directory / (label + "-relay-any.pcap")
        require(capture.is_file()
                and traffic.get("pcap_sha256") == sha256(capture),
                "feedback capture digest mismatch")
        native = run.get("native_receipt", {})
        require(native.get("qualified") is True and native.get("tasks") == len(tasks),
                "feedback native replay incomplete")
    return analyzed


def run_feedback_cell(archive, seed, contract=FEEDBACK_CONTRACT):
    window = "orders" in contract
    subprocess.run([
        sys.executable, str(HERE / "run_dynamic.py"),
        "--feedback-window" if window else "--feedback-v2", "--participation-study",
        "--comparison-condition", contract["condition"],
        "--availability-profile", contract["profile"],
        "--seed", str(seed),
        "--window-ms", str(contract["window_ms"]),
        "--period-ms", str(contract["period_ms"]),
        "--handler-ms", str(contract["handler_ms"]),
        "--output-dir", str(archive),
    ], check=True)


def ensure_feedback_cell(archive, seed, *, run=None, contract=FEEDBACK_CONTRACT):
    """Reuse a complete block on restart; never rerun normal business failures."""
    if archive.exists():
        try:
            return validate_feedback_cell(archive, seed, contract=contract), False
        except Exception as error:
            raise RuntimeError(
                "incomplete feedback cell " + str(archive) +
                "; preserve it and move it aside before a documented whole-block "
                "retry: " + str(error)) from error
    if run is None:
        run_feedback_cell(archive, seed, contract)
    else:
        run(archive, seed)
    return validate_feedback_cell(archive, seed, contract=contract), True


def run_feedback_matrix(root, contract=None):
    if contract is None:
        contract = FEEDBACK_CONTRACT
    root = Path(root).resolve()
    root.mkdir(parents=True, exist_ok=True)
    with (root / ".matrix.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise RuntimeError("feedback matrix is already running") from error
        freeze_path = root / "freeze.json"
        if freeze_path.exists():
            freeze = json.loads(freeze_path.read_text())
            require(freeze.get("schema") == contract["schema"]
                    and freeze.get("contract") == contract,
                    "feedback matrix contract changed")
        else:
            freeze = {"schema": contract["schema"],
                      "contract": contract, "provenance": None}
            write_json(freeze_path, freeze)
        analyzer = HERE / "analyze_spec206.py"
        for index, seed in enumerate(contract["seeds"]):
            archive = root / cell_name(index, contract["profile"])
            manifest, started = ensure_feedback_cell(archive, seed, contract=contract)
            print("MATRIX_START" if started else "MATRIX_REUSE", archive.name,
                  flush=True)
            provenance = frozen_provenance(manifest)
            if freeze.get("provenance") is None:
                freeze["provenance"] = provenance
                write_json(freeze_path, freeze)
            elif freeze["provenance"] != provenance:
                raise RuntimeError("feedback source/binary identity changed: "
                                   + archive.name)
            replay = subprocess.run([sys.executable, str(analyzer), str(archive)],
                                    capture_output=True, text=True)
            if replay.returncode:
                raise RuntimeError("feedback analyzer rejected " + archive.name + ": "
                                   + replay.stderr.strip())
            analyzed = json.loads(replay.stdout)
            validate_feedback_reanalysis(archive, manifest, seed, analyzed, contract)
            receipt = archive / "reanalysis.json"
            if receipt.exists() and json.loads(receipt.read_text()) != analyzed:
                raise RuntimeError("feedback reanalysis changed: " + archive.name)
            if not receipt.exists():
                write_json(receipt, analyzed)
            print("MATRIX_QUALIFIED", archive.name,
                  " ".join(f"{run.get('cell', run['arm'])}={run['successes']}/{run['tasks']}"
                           for run in analyzed["runs"]), flush=True)
        print("MATRIX_COMPLETE", root, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-root", required=True)
    parser.add_argument("--task-busy-followup", action="store_true")
    parser.add_argument("--spec207-coarse", action="store_true")
    parser.add_argument("--feedback-v2", action="store_true",
                        help="run the frozen twelve-block feedback ablation")
    parser.add_argument("--feedback-window", action="store_true")
    parser.add_argument("--window-fast", action="store_true")
    args = parser.parse_args()
    if args.window_fast and not args.feedback_window:
        parser.error("--window-fast requires --feedback-window")
    if args.feedback_window:
        if args.feedback_v2 or args.task_busy_followup or args.spec207_coarse:
            parser.error("choose one matrix design")
        run_feedback_matrix(Path(args.output_root), window_contract(args.window_fast))
        return
    if args.feedback_v2 and (args.task_busy_followup or args.spec207_coarse):
        parser.error("choose one matrix design")
    if args.feedback_v2:
        run_feedback_matrix(Path(args.output_root))
        return
    if args.task_busy_followup and args.spec207_coarse:
        parser.error("choose one follow-up")
    contract = dict(CONTRACT)
    if args.task_busy_followup or args.spec207_coarse:
        contract["schema"] = ("ndnsf-spec207-coarse-matrix-v1" if args.spec207_coarse else
                              "ndnsf-spec206-task-busy-v1")
        contract["conditions"] = [{"name": "task-busy-fast", "condition": "task-busy",
                                   "profile": "fast"}]
    if args.spec207_coarse:
        contract["arm_rotation"] = "seed modulo two over SOLICIT, ADS_COARSE"
    root = Path(args.output_root).resolve()
    root.mkdir(parents=True, exist_ok=True)
    with (root / ".matrix.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        freeze_path = root / "freeze.json"
        if freeze_path.exists():
            freeze = json.loads(freeze_path.read_text())
            if freeze["contract"] != contract:
                raise RuntimeError("formal matrix contract changed")
        else:
            freeze = {"contract": contract, "provenance": None}
            write_json(freeze_path, freeze)
        analyzer = HERE / "analyze_spec206.py"
        for block, seed in enumerate(contract["seeds"]):
            conditions = contract["conditions"]
            conditions = conditions[block % len(conditions):] + conditions[:block % len(conditions)]
            for condition in conditions:
                name = f"block-{block + 1}-{condition['name']}"
                archive = root / name
                receipt = archive / "reanalysis.json"
                if not archive.exists():
                    print("MATRIX_START", name, flush=True)
                    subprocess.run([
                        sys.executable, str(HERE / "run_dynamic.py"),
                        "--comparison-condition", condition["condition"],
                        "--availability-profile", condition["profile"],
                        "--comparison-attempt-ms", str(contract["baseline_attempt_ms"]),
                        "--seed", str(seed),
                        "--window-ms", str(contract["window_ms"]),
                        "--period-ms", str(contract["period_ms"]),
                        "--output-dir", str(archive),
                        *(["--spec207-coarse"] if args.spec207_coarse else []),
                    ], check=True)
                manifest_path = archive / "manifest.json"
                manifest = json.loads(manifest_path.read_text())
                if (manifest["schema"] != ("ndnsf-spec207-coarse-v1" if args.spec207_coarse
                                          else "ndnsf-spec206-comparison-v1") or
                        manifest["status"] != "ACTORS_COMPLETE_UNQUALIFIED" or
                        manifest["condition"] != condition["condition"] or
                        manifest["availability_trace"]["profile"] !=
                        ("stable" if condition["condition"] == "stable" else condition["profile"]) or
                        manifest["baseline_attempt_ms"] != contract["baseline_attempt_ms"] or
                        manifest["seed"] != seed or len(manifest["runs"]) !=
                        (2 if args.spec207_coarse else 3)):
                    raise RuntimeError("formal cell incomplete or mismatched: " + name)
                provenance = {
                    "source_sha256": manifest["source_sha256"],
                    "baseline_sources": manifest.get("baseline_sources", {}),
                    "binaries": manifest["binaries"],
                    "analyzer_sha256": sha256(analyzer),
                }
                if freeze["provenance"] is None:
                    freeze["provenance"] = provenance
                    write_json(freeze_path, freeze)
                elif freeze["provenance"] != provenance:
                    raise RuntimeError("formal source/binary identity changed: " + name)
                result = subprocess.run(
                    [sys.executable, str(analyzer), str(archive)],
                    capture_output=True, text=True)
                if result.returncode != 0:
                    raise RuntimeError("formal analyzer rejected " + name + ": " +
                                       result.stderr.strip())
                analyzed = json.loads(result.stdout)
                if (analyzed["manifest_sha256"] != sha256(manifest_path) or
                        analyzed["analyzer_sha256"] != provenance["analyzer_sha256"] or
                        {run["arm"] for run in analyzed["runs"]} !=
                        ({"SOLICIT", "ADS_COARSE"} if args.spec207_coarse else
                         {"SOLICIT", "NSC", "GRPC"})):
                    raise RuntimeError("formal reanalysis incomplete: " + name)
                if receipt.exists() and json.loads(receipt.read_text()) != analyzed:
                    raise RuntimeError("formal receipt changed: " + name)
                if not receipt.exists():
                    write_json(receipt, analyzed)
                print("MATRIX_QUALIFIED", name,
                      " ".join(f"{run.get('cell', run['arm'])}={run['successes']}/{run['tasks']}"
                               for run in analyzed["runs"]), flush=True)
        print("MATRIX_COMPLETE", root, flush=True)


if __name__ == "__main__":
    main()
