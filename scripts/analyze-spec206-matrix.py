#!/usr/bin/env python3
"""Recompute the frozen Spec206 matrix and paired block summaries."""

import argparse
import hashlib
import json
from pathlib import Path
import random
import statistics
import subprocess
import sys


REPO = Path(__file__).resolve().parents[1]
SYSTEM_BENEFITS = REPO / "Experiments/system-benefits"
sys.path.insert(0, str(SYSTEM_BENEFITS))
from run_spec206_matrix import (FEEDBACK_CONTRACT, cell_name,
                                frozen_provenance, window_contract, validate_feedback_cell,
                                validate_feedback_reanalysis)

ANALYZER = REPO / "Experiments/system-benefits/analyze_spec206.py"
ARMS = ("SOLICIT", "NSC", "GRPC")
FEEDBACK_CONTRASTS = (("FEEDBACK", "ACK_ALL_USER_FILTER"),
                      ("FEEDBACK", "ACK_ALL"),
                      ("ACK_ALL_USER_FILTER", "ACK_ALL"))
WINDOW_CONTRASTS = (("F175", "F250"), ("U175", "U250"), ("F175", "U175"), ("F250", "U250"))
FEEDBACK_METRICS = ("success_rate_pp", "success_rate", "failure_penalty_ms",
                    "gross_ip_kib_per_task", "attempts_per_task")


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def require(value, reason):
    if not value:
        raise ValueError(reason)


def interval(values, seed):
    rng = random.Random(seed)
    count = len(values)
    samples = sorted(statistics.mean(values[rng.randrange(count)] for _ in range(count))
                     for _ in range(FEEDBACK_CONTRACT["bootstrap_samples"]))
    first, second = FEEDBACK_CONTRACT["interval_percentiles"]
    return [samples[round((first / 100) * (len(samples) - 1))],
            samples[round((second / 100) * (len(samples) - 1))]]


def reanalyze(directory):
    result = subprocess.run([sys.executable, str(ANALYZER), str(directory)],
                            capture_output=True, text=True)
    require(result.returncode == 0,
            "feedback analyzer rejected " + Path(directory).name + ": " +
            result.stderr.strip())
    return json.loads(result.stdout)


def block_arm(run):
    outcomes = {row["task"]: row for row in run["outcomes"]}
    tasks = len(outcomes)
    successes = [row["latency_ms"] for row in outcomes.values() if row["success"]]
    penalties = [row["latency_ms"] if row["success"] else 2000.0
                 for row in outcomes.values()]
    strata = {}
    for row in outcomes.values():
        key = row["class"] + ("/a_eligible" if row["a_eligible_at_arrival"]
                              else "/a_ineligible")
        bucket = strata.setdefault(key, {"tasks": 0, "successes": 0})
        bucket["tasks"] += 1
        bucket["successes"] += int(row["success"])
    diagnostics = run["diagnostics"]
    decisions = diagnostics["decisions"]
    traffic = run["traffic"]
    callbacks = [row["callback_ms"] for row in decisions
                 if row["callback_ms"] is not None]
    return {
        "run_id": run["run_id"],
        "tasks": tasks,
        "successes": run["successes"],
        "client_successes": run["client_successes"],
        "success_rate": run["successes"] / tasks,
        "success_latency_ms": successes,
        "success_latency_n": len(successes),
        "success_latency_median_ms": statistics.median(successes) if successes else None,
        "penalty_latency_ms": penalties,
        "failure_penalty_mean_ms": statistics.mean(penalties),
        "attempts": run["attempts"],
        "attempts_per_planned_task": run["attempts"] / tasks,
        "explicit_declines": diagnostics["explicit_declines"],
        "eligible_executions": diagnostics["eligible_executions"],
        "ineligible_executions": diagnostics["ineligible_executions"],
        "empty_selections": diagnostics["empty_selections"],
        "absent_selections": diagnostics["absent_selections"],
        "late_executions": run["late_executions"],
        "duplicate_executions": run["duplicate_executions"],
        "decision_counts": {
            key: sum(row[key] for row in decisions if row[key] is not None)
            for key in ("candidates", "resource_eligible", "remaining")},
        "callback_ms_mean": statistics.mean(callbacks) if callbacks else None,
        "callback_ms_median": statistics.median(callbacks) if callbacks else None,
        "decisions": decisions,
        "traffic": traffic,
        "gross_ip_kib_per_planned_task": traffic["ip_bytes"] / (1024 * tasks),
        "strata": strata,
    }


def paired_outcomes(left, right):
    left_rows = {row["task"]: row for row in left["outcomes"]}
    right_rows = {row["task"]: row for row in right["outcomes"]}
    require(set(left_rows) == set(right_rows), "paired task cohorts differ")
    sequences = sorted(left_rows)
    categories = {"both_success": [], "left_only": [], "right_only": [], "both_fail": []}
    for sequence in sequences:
        left_success = left_rows[sequence]["success"] is True
        right_success = right_rows[sequence]["success"] is True
        category = ("both_success" if left_success and right_success else
                    "left_only" if left_success else
                    "right_only" if right_success else "both_fail")
        categories[category].append(sequence)
    return {"tasks": len(sequences),
            **{key: len(value) for key, value in categories.items()},
            "sequences": categories}


def block_contrast(left, right, pair):
    return {
        "success_rate_pp": 100 * (pair["left_only"] - pair["right_only"]) / pair["tasks"],
        "success_rate": (pair["left_only"] - pair["right_only"]) / pair["tasks"],
        "failure_penalty_ms": (left["failure_penalty_mean_ms"] -
                               right["failure_penalty_mean_ms"]),
        "gross_ip_kib_per_task": (left["gross_ip_kib_per_planned_task"] -
                                  right["gross_ip_kib_per_planned_task"]),
        "attempts_per_task": (left["attempts_per_planned_task"] -
                              right["attempts_per_planned_task"]),
    }


def describe_blocks(values, seed):
    return {"mean": statistics.mean(values), "block_bootstrap_95_ci": interval(values, seed),
            "positive_blocks": sum(value > 0 for value in values),
            "zero_blocks": sum(value == 0 for value in values),
            "negative_blocks": sum(value < 0 for value in values), "blocks": values}


def window_interaction(seed, runs):
    """Keep the six preassigned visits in each stratum, even when no callback fired."""
    states = ("LHHL" if seed < 30104 else "HLLH") * 3
    costs, gaps = {}, {}
    for state in ("L", "H"):
        costs[state] = {}
        for cell, run in runs.items():
            rows = {row["task"]: row["first"] for row in run["outcomes"]}
            require(set(rows) == set(range(1, 14)), "incomplete window task roster")
            values = [rows[j]["callback_cost_ms"] for j, s in enumerate(states, 2) if s == state]
            costs[state][cell] = statistics.mean(values)
        y = costs[state]
        gaps[state] = (y["F250"] - y["F175"]) - (y["U250"] - y["U175"])
    return {"first_cost_ms": costs, "gap_ms": gaps, "interaction_ms": gaps["L"] - gaps["H"]}


def summarize_receipts(blocks, contract=FEEDBACK_CONTRACT):
    """Aggregate already-validated receipts; failures stay in the denominator."""
    window = "orders" in contract
    comparisons = WINDOW_CONTRASTS if window else FEEDBACK_CONTRASTS
    results = []
    for block in blocks:
        runs = block["runs"]
        require(set(runs) == set(contract["arms"]), "feedback arm roster mismatch")
        arms = {arm: block_arm(runs[arm]) for arm in contract["arms"]}
        pairs, contrasts = {}, {}
        for left_arm, right_arm in comparisons:
            pair = paired_outcomes(runs[left_arm], runs[right_arm])
            key = left_arm + "_vs_" + right_arm
            pairs[key] = {"left_arm": left_arm, "right_arm": right_arm, **pair}
            contrasts[left_arm + "_minus_" + right_arm] = block_contrast(
                arms[left_arm], arms[right_arm], pair)
        results.append({"index": block["index"], "seed": block["seed"],
                        "archive": block["archive"],
                        "manifest_sha256": block["manifest_sha256"],
                        "reanalysis_sha256": block["reanalysis_sha256"],
                        "arm_order": list(runs),
                        "arms": arms, "pairs": pairs, "contrasts": contrasts})

        if window:
            for cell, run in runs.items():
                arms[cell]["first"] = [dict(task=r["task"], **r["first"]) for r in run["outcomes"]]
            if contract["profile"] == "window-paired":
                results[-1]["window"] = window_interaction(block["seed"], runs)

    arm_summary = {}
    for arm in contract["arms"]:
        rows = [block["arms"][arm] for block in results]
        successes = [value for row in rows for value in row["success_latency_ms"]]
        penalties = [value for row in rows for value in row["penalty_latency_ms"]]
        strata = {}
        for row in rows:
            for key, value in row["strata"].items():
                bucket = strata.setdefault(key, {"tasks": 0, "successes": 0})
                bucket["tasks"] += value["tasks"]
                bucket["successes"] += value["successes"]
        decisions = [value for row in rows for value in row["decisions"]]
        callbacks = [value["callback_ms"] for value in decisions
                     if value["callback_ms"] is not None]
        tasks = sum(row["tasks"] for row in rows)
        traffic = sum(row["traffic"]["ip_bytes"] for row in rows)
        arm_summary[arm] = {
            "successes": sum(row["successes"] for row in rows),
            "client_successes": sum(row["client_successes"] for row in rows),
            "tasks": tasks,
            "success_rate": sum(row["successes"] for row in rows) / tasks,
            "success_latency_n": len(successes),
            "success_latency_mean_ms": statistics.mean(successes) if successes else None,
            "success_latency_median_ms": statistics.median(successes) if successes else None,
            "failure_penalty_mean_ms": statistics.mean(penalties),
            "attempts": sum(row["attempts"] for row in rows),
            "attempts_per_planned_task": sum(row["attempts"] for row in rows) / tasks,
            "explicit_declines": sum(row["explicit_declines"] for row in rows),
            "eligible_executions": sum(row["eligible_executions"] for row in rows),
            "ineligible_executions": sum(row["ineligible_executions"] for row in rows),
            "empty_selections": sum(row["empty_selections"] for row in rows),
            "absent_selections": sum(row["absent_selections"] for row in rows),
            "late_executions": sum(row["late_executions"] for row in rows),
            "duplicate_executions": sum(row["duplicate_executions"] for row in rows),
            "decision_counts": {
                key: sum(row["decision_counts"][key] for row in rows)
                for key in ("candidates", "resource_eligible", "remaining")},
            "callback_ms_mean": statistics.mean(callbacks) if callbacks else None,
            "callback_ms_median": statistics.median(callbacks) if callbacks else None,
            "gross_ip_bytes": traffic,
            "gross_ip_kib_per_planned_task": traffic / (1024 * tasks),
            "strata": strata,
        }

    contrast_summary = {}
    for left_arm, right_arm in comparisons:
        name = left_arm + "_minus_" + right_arm
        rows = [block["contrasts"][name] for block in results]
        metrics = {}
        for metric in FEEDBACK_METRICS:
            values = [row[metric] for row in rows]
            metrics[metric] = describe_blocks(values, contract["bootstrap_seed"])
        contrast_summary[name] = {
            "left_arm": left_arm, "right_arm": right_arm,
            "primary": (name == "F175_minus_F250" and contract["profile"] == "fast"
                        if window else name == "FEEDBACK_minus_ACK_ALL_USER_FILTER"),
            "metrics": metrics,
        }

    positions = sum(block["arms"][contract["arms"][0]]["tasks"]
                    for block in results)
    executions = sum(row["tasks"] for block in results
                     for row in block["arms"].values())
    ceiling = all(row["successes"] == row["tasks"]
                  for block in results for row in block["arms"].values())
    summary = {
        "schema": contract["summary_schema"],
        "contract": contract,
        "scope": "paired planned-task outcomes; failures retained; block bootstrap",
        "blocks": results,
        "arms": arm_summary,
        "contrasts": contrast_summary,
        "ceiling_effect": ceiling,
        "ceiling_note": ("all arms completed every planned task; a zero interval "
                         "describes this observed range, not a proof of no effect")
                        if ceiling else None,
        "statistical_scale": {
            "blocks": len(results),
            "planned_task_positions": positions,
            "arm_executions": executions,
            "tasks_per_block": contract["tasks_per_block"],
            "bootstrap_seed": contract["bootstrap_seed"],
            "bootstrap_samples": contract["bootstrap_samples"],
            "independent_unit": ("seed block carrying all four cells" if window
                                 else "seed block carrying all three arms"),
            "note": "planned tasks are not independent replicates",
        },
    }

    if window:
        summary["statistical_scale"]["note"] = "paired four-cell blocks, not independent visits"
        if contract["profile"] == "window-paired":
            values = [r["window"]["interaction_ms"] for r in results]
            summary["interaction_ms"] = describe_blocks(values, contract["bootstrap_seed"])
            summary["by_state_order_ms"] = {
                order: statistics.mean(r["window"]["interaction_ms"] for r in results
                                       if (r["seed"] < 30104) == (order == "LHHL"))
                for order in ("LHHL", "HLLH")}
        else:
            latency = contrast_summary["F175_minus_F250"]["metrics"]["failure_penalty_ms"]
            f, u, original = (arm_summary[name] for name in ("F175", "U175", "F250"))
            summary["engineering_criteria"] = {
                "faster_than_F250": latency["mean"] < 0 and latency["block_bootstrap_95_ci"][1] < 0,
                "no_fewer_successes": f["successes"] >= max(u["successes"], original["successes"]),
                "less_traffic_than_U175": f["gross_ip_bytes"] < u["gross_ip_bytes"],
                "no_late_or_duplicate_executions": f["late_executions"] == f["duplicate_executions"] == 0,
            }
    return summary


def feedback_summary(root, *, reanalyze_cell=reanalyze, expected_contract=FEEDBACK_CONTRACT):
    root = Path(root).resolve()
    freeze_path = root / "freeze.json"
    require(freeze_path.is_file(), "missing feedback freeze")
    freeze = json.loads(freeze_path.read_text())
    contract = freeze.get("contract")
    require(contract == expected_contract
            and freeze.get("schema") == contract["schema"],
            "feedback matrix contract changed")
    provenance = freeze.get("provenance")
    require(isinstance(provenance, dict), "feedback matrix is not frozen")
    blocks = []
    tag = "cell" if "orders" in contract else "arm"
    for index, seed in enumerate(contract["seeds"]):
        archive = root / cell_name(index, contract["profile"])
        manifest = validate_feedback_cell(archive, seed, contract=contract)
        require(frozen_provenance(manifest) == provenance,
                "feedback source/binary identity changed: " + archive.name)
        stored_path = archive / "reanalysis.json"
        require(stored_path.is_file(),
                "missing feedback reanalysis receipt: " + archive.name)
        stored = json.loads(stored_path.read_text())
        replayed = reanalyze_cell(archive)
        validate_feedback_reanalysis(archive, manifest, seed, replayed, contract)
        require(replayed == stored,
                "stored feedback reanalysis differs: " + archive.name)
        blocks.append({
            "index": index + 1, "seed": seed, "archive": archive.name,
            "manifest_sha256": digest(archive / "manifest.json"),
            "reanalysis_sha256": digest(stored_path),
            "runs": {run[tag]: run for run in replayed["runs"]},
        })
    result = summarize_receipts(blocks, contract)
    result.update(freeze_sha256=digest(freeze_path), provenance=provenance)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root")
    parser.add_argument("--spec207-coarse", action="store_true")
    parser.add_argument("--feedback-v2", action="store_true",
                        help="recompute the twelve-block feedback ablation")
    parser.add_argument("--feedback-window", action="store_true")
    parser.add_argument("--window-fast", action="store_true")
    args = parser.parse_args()
    if args.window_fast and not args.feedback_window:
        parser.error("--window-fast requires --feedback-window")
    if args.feedback_window:
        if args.feedback_v2 or args.spec207_coarse:
            parser.error("choose one matrix design")
        contract = window_contract(args.window_fast)
        print(json.dumps(feedback_summary(args.root, expected_contract=contract), sort_keys=True))
        return
    if args.feedback_v2 and args.spec207_coarse:
        parser.error("choose one matrix design")
    root = Path(args.root).resolve()
    if args.feedback_v2:
        print(json.dumps(feedback_summary(root), sort_keys=True))
        return
    arms = ("SOLICIT", "ADS_COARSE") if args.spec207_coarse else ARMS
    freeze = json.loads((root / "freeze.json").read_text())
    contract = freeze["contract"]
    require(freeze["provenance"]["analyzer_sha256"] == digest(ANALYZER),
            "analyzer differs from frozen source")
    require(contract["schema"] in (("ndnsf-spec207-coarse-matrix-v1",) if args.spec207_coarse
                                    else ("ndnsf-spec206-formal-matrix-v2",
                                          "ndnsf-spec206-task-busy-v1")),
            "wrong matrix design")
    result = {"schema": ("ndnsf-spec207-matrix-summary-v1" if args.spec207_coarse else
                          "ndnsf-spec206-matrix-summary-v2"), "contract": contract,
              "freeze_sha256": digest(root / "freeze.json"), "conditions": []}
    for condition in contract["conditions"]:
        blocks = []
        for index, seed in enumerate(contract["seeds"]):
            archive = root / f"block-{index + 1}-{condition['name']}"
            manifest_path = archive / "manifest.json"
            manifest = json.loads(manifest_path.read_text())
            expected_order = list(arms[seed % len(arms):] + arms[:seed % len(arms)])
            require(manifest["source_sha256"] == freeze["provenance"]["source_sha256"]
                    and manifest.get("baseline_sources", {}) == freeze["provenance"]["baseline_sources"]
                    and manifest["binaries"] == freeze["provenance"]["binaries"]
                    and manifest["seed"] == seed
                    and manifest["condition"] == condition["condition"]
                    and manifest["arm_order"] == expected_order
                    and manifest["baseline_attempt_ms"] == contract["baseline_attempt_ms"],
                    "formal provenance or condition mismatch: " + str(archive))
            completed = subprocess.run(
                [sys.executable, str(ANALYZER), str(archive)],
                check=True, capture_output=True, text=True)
            receipt = json.loads(completed.stdout)
            require(receipt == json.loads((archive / "reanalysis.json").read_text())
                    and receipt["manifest_sha256"] == digest(manifest_path)
                    and {run["arm"] for run in receipt["runs"]} == set(arms),
                    "formal receipt mismatch: " + str(archive))
            runs = {run["arm"]: run for run in receipt["runs"]}
            task_count = len(runs["SOLICIT"]["outcomes"])
            require(task_count == 13 and all(run["tasks"] == task_count for run in runs.values()),
                    "formal task cohort mismatch")
            block = {"seed": seed, "arms": {}}
            for arm in arms:
                run = runs[arm]
                outcomes = {row["task"]: row for row in run["outcomes"]}
                require(set(outcomes) == set(range(1, task_count + 1)),
                        "task IDs missing or duplicated")
                success = [row["latency_ms"] for row in outcomes.values() if row["success"]]
                block["arms"][arm] = {
                    "successes": run["successes"],
                    "client_successes": run["client_successes"],
                    "duplicate_executions": run["duplicate_executions"],
                    "late_executions": run["late_executions"],
                    "success_latency_ms": success,
                    "penalty_latency_ms": [row["latency_ms"] if row["success"] else 2000.0
                                           for row in outcomes.values()],
                    "ip_bytes": run["traffic"]["ip_bytes"],
                    "attempts": run["attempts"],
                    "health_checks": run["health_checks"],
                    "diagnostics": run.get("diagnostics"),
                    "pcap_sha256": run["traffic"]["pcap_sha256"],
                }
            blocks.append(block)
        arm_summary = {}
        for arm in arms:
            rows = [block["arms"][arm] for block in blocks]
            successes = [ms for row in rows for ms in row["success_latency_ms"]]
            arm_summary[arm] = {
                "successes": sum(row["successes"] for row in rows),
                "client_successes": sum(row["client_successes"] for row in rows),
                "duplicate_executions": sum(row["duplicate_executions"] for row in rows),
                "late_executions": sum(row["late_executions"] for row in rows),
                "tasks": 13 * len(rows),
                "success_rate": sum(row["successes"] for row in rows) / (13 * len(rows)),
                "success_latency_mean_ms": statistics.mean(successes) if successes else None,
                "failure_penalty_mean_ms": statistics.mean(
                    ms for row in rows for ms in row["penalty_latency_ms"]),
                "gross_ip_kib_per_planned_task":
                    sum(row["ip_bytes"] for row in rows) / (1024 * 13 * len(rows)),
                "attempts_per_planned_task": sum(row["attempts"] for row in rows) / (13 * len(rows)),
                "health_checks_per_window":
                    statistics.mean(row["health_checks"] for row in rows)
                    if arm == "GRPC" else None,
            }
            if args.spec207_coarse:
                ages = [age for row in rows
                        for age in row["diagnostics"]["selected_advertisement_age_ms"]]
                arm_summary[arm]["selected_snapshot_age_mean_ms"] = (
                    statistics.mean(ages) if ages else None)
                for field in ("failed_invocations", "status_queries", "accepted_initial_ads",
                              "selected_long_advertisements", "selected_short_statuses"):
                    arm_summary[arm][field] = sum(row["diagnostics"][field] for row in rows)
        contrasts = {}
        for other in arms[1:]:
            differences = {
                "success_rate": [
                    (block["arms"]["SOLICIT"]["successes"] -
                     block["arms"][other]["successes"]) / 13 for block in blocks],
                "failure_penalty_ms": [statistics.mean(block["arms"]["SOLICIT"]["penalty_latency_ms"])
                                       - statistics.mean(block["arms"][other]["penalty_latency_ms"])
                                       for block in blocks],
                "gross_ip_kib_per_task": [
                    (block["arms"]["SOLICIT"]["ip_bytes"] - block["arms"][other]["ip_bytes"])
                    / (1024 * 13) for block in blocks],
                "attempts_per_task": [
                    (block["arms"]["SOLICIT"]["attempts"] - block["arms"][other]["attempts"])
                    / 13 for block in blocks],
            }
            contrasts["SOLICIT_minus_" + other] = {
                metric: {"mean": statistics.mean(values),
                         "block_bootstrap_95_ci": interval(values, 20600 + len(contrasts) * 10 + n)}
                for n, (metric, values) in enumerate(differences.items())
            }
        result["conditions"].append({"name": condition["name"], "blocks": blocks,
                                     "arms": arm_summary, "contrasts": contrasts})
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
