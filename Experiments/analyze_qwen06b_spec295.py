#!/usr/bin/env python3
"""Spec 295 Qwen analysis: per-strategy metrics, Regret, held-out and S9.

Inputs
------
Tier A results JSONL (schema ``ndnsf-spec295-tier-a-result-v1``): one row per
scenario x strategy::

    {"schema": "ndnsf-spec295-tier-a-result-v1", "scenario_id": "tierA-0000",
     "strategy": "spec295-joint", "status": "COMPLETE" | "FAILED",
     "cost_ms": 123.4, "planning_ms": 4.2,
     "fallback_reason": null | "QUEUE_WAIT_UNKNOWN",
     "rate_source": null | "PROBE_SPAN_GOODPUT" | "DATA_FETCH",
     "wait_source": null | "offer_estimated_wait_ms" | "calibrated_queue_bound"}

Tier B results: ``<tier-b-results>/<suite>/<run_id>/attempt-N/result.json``
with the ``ndnsf-spec295-run-result-v1`` schema emitted by
``Experiments/run_qwen06b_spec295_suite.py`` (aggregate
``<tier-b-results>/<suite>/<run_id>/result.json`` is also accepted).

Metrics
-------
* Per-strategy metrics: n, complete count, cost mean/median/P95, planning_ms
  mean/median/P95/P99, fallback count, zero-assertion pass rate.
* Oracle-Best: per scenario, the minimum cost over executed strategies
  (status COMPLETE, finite cost).  ``oracle-best`` is reported as its own
  pseudo-strategy row.
* Regret: ``(strategy_cost - oracle_best_cost) / oracle_best_cost`` per
  scenario, using the strategy's aggregate cost for that scenario (Tier B:
  median over COMPLETE repeats).  Only scenarios where both the strategy and
  oracle-best are available contribute.
* P50/P95/P99 computed with the nearest-rank method on regret and planning_ms.
* S8 held-out generalization: only scenarios whose manifest split is
  ``heldout_test`` (and ``heldout: true``); reports regret for every strategy
  and the joint-vs-baseline comparison.
* S9 ablation table: one row per ablation id with the unablated baseline
  (same scenarios, ``spec295-joint`` runs) and the observed delta.
* Phase-boundary CSV: per strategy and network variable (bandwidth_mbps,
  delay_ms, loss_percent) the binned mean cost/regret on Tier A scenarios.
* JSON summary + Markdown report written to ``--output-dir``.

``--self-test`` synthesises a small valid Tier A results JSONL, Tier B result
dirs and a manifest copy in a temporary directory, runs the analysis, asserts
the metric/regret/percentile definitions and prints PASS.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import shutil
import statistics
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
DATASET_DIR = REPO / "Experiments" / "fixtures" / "spec295-dataset"
DEFAULT_TIER_A = DATASET_DIR / "tier-a-2000.jsonl"
DEFAULT_MANIFEST = DATASET_DIR / "tier-b-minindn-manifest.json"
DEFAULT_TIER_A_RESULTS = Path("/var/lib/ndnsf-di/spec295-results/tier-a-results.jsonl")
DEFAULT_TIER_B_RESULTS = Path("/var/lib/ndnsf-di/spec295-results")
DEFAULT_OUTPUT_DIR = Path("/var/lib/ndnsf-di/spec295-results/analysis")

SCHEMA_TIER_A_RESULT = "ndnsf-spec295-tier-a-result-v1"
SCHEMA_RUN_RESULT = "ndnsf-spec295-run-result-v1"
STRATEGIES = (
    "single",
    "pp-equal",
    "pp-offset",
    "pp-3-equal",
    "pp-4-equal",
    "tp-2-sym",
    "tp-2-asym",
    "v4-legacy",
    "spec295-joint",
)
ORACLE = "oracle-best"
S8_HELDOUT_STRATEGIES = (
    "single",
    "pp-equal",
    "pp-3-equal",
    "tp-2-sym",
    "v4-legacy",
    "spec295-joint",
)
ABLATIONS = (
    "ablate-cold-capacity",
    "ablate-cpu-v2",
    "ablate-network-loss-wire",
    "ablate-joint-dp",
    "ablate-warm-residency",
)


# ---------------------------------------------------------------------------
# Statistics helpers
# ---------------------------------------------------------------------------


def percentile(values, p: float):
    """Nearest-rank percentile (p in [0, 100]); None for empty input.

    Nearest rank: sort ascending, index = ceil(p/100 * n) - 1, clamped.
    Deterministic and dependency-free; for n=2 p=50 returns the lower value.
    """
    data = sorted(float(value) for value in values if value is not None and math.isfinite(float(value)))
    if not data:
        return None
    if p <= 0:
        return data[0]
    if p >= 100:
        return data[-1]
    rank = int(math.ceil(p / 100.0 * len(data)))
    index = max(0, min(len(data) - 1, rank - 1))
    return data[index]


def percentile_summary(values) -> dict:
    data = [float(value) for value in values if value is not None and math.isfinite(float(value))]
    return {
        "count": len(data),
        "min": min(data) if data else None,
        "p50": percentile(data, 50),
        "p90": percentile(data, 90),
        "p95": percentile(data, 95),
        "p99": percentile(data, 99),
        "max": max(data) if data else None,
        "mean": statistics.fmean(data) if data else None,
        "median": statistics.median(data) if data else None,
    }


def regret_value(strategy_cost, oracle_cost):
    if strategy_cost is None or oracle_cost is None:
        return None
    if not math.isfinite(strategy_cost) or not math.isfinite(oracle_cost):
        return None
    if oracle_cost <= 0:
        return None
    return (strategy_cost - oracle_cost) / oracle_cost


# ---------------------------------------------------------------------------
# Loading
# ---------------------------------------------------------------------------


def load_tier_a_dataset(path: Path) -> dict:
    rows = {}
    for index, line in enumerate(Path(path).read_text(encoding="utf-8").splitlines()):
        if not line.strip():
            continue
        row = json.loads(line)
        if row.get("schema") not in ("ndnsf-spec295-scenario-sample-v1",
                                     "ndnsf-spec295-hetero-scenario-v1",
                                     "ndnsf-spec295-hetero-scenario-v2"):
            raise ValueError(f"{path}:{index + 1}: unexpected Tier A schema")
        if row["scenario_id"] in rows:
            raise ValueError(f"duplicate scenario {row['scenario_id']}")
        rows[row["scenario_id"]] = row
    return rows


def load_manifest(path: Path) -> dict:
    manifest = json.loads(Path(path).read_text(encoding="utf-8"))
    if manifest.get("schema") != "ndnsf-spec295-tier-b-manifest-v1":
        raise ValueError(f"unexpected manifest schema in {path}")
    return manifest


def load_tier_a_results(path: Path) -> list:
    """Load Tier A result rows from a JSONL file or a directory of JSONL files."""
    files = []
    path = Path(path)
    if path.is_dir():
        files = sorted(path.glob("*.jsonl"))
    elif path.is_file():
        files = [path]
    else:
        raise FileNotFoundError(f"Tier A results not found: {path}")
    rows = []
    for file in files:
        for index, line in enumerate(file.read_text(encoding="utf-8").splitlines()):
            if not line.strip():
                continue
            row = json.loads(line)
            if row.get("schema") != SCHEMA_TIER_A_RESULT:
                raise ValueError(f"{file}:{index + 1}: unexpected Tier A result schema")
            rows.append(row)
    return rows


def _recorded_resources(document, directory):
    if "provider_resources" in document:
        return document["provider_resources"]
    if not document.get("configuration_sha256"):
        return None
    # Earlier attempts retained the exact deployment alongside their result.
    try:
        raw = (directory / "deployment.json").read_bytes()
    except OSError:
        return None
    if hashlib.sha256(raw).hexdigest() != document["configuration_sha256"]:
        return None
    from run_qwen06b_spec295_suite import deployment_provider_resources
    return deployment_provider_resources(json.loads(raw))


def load_tier_b_results(root: Path) -> list:
    """Load Tier B run results under ``<root>/<suite>/<run_id>/attempt-N/result.json``.

    Prefers each attempt's result.json; an aggregate run result.json is used
    only when no attempt files exist.  Returns one dict per attempt with
    ``suite``, ``run_id``, ``scenario_id``, ``strategy``, ``attempt``,
    ``status``, ``cost_ms``, ``planning_ms``, ``fallback_reason``,
    ``rate_source``, ``wait_source``.
    """
    root = Path(root)
    rows = []
    if not root.is_dir():
        return rows
    for suite_dir in sorted(p for p in root.iterdir() if p.is_dir()):
        suite = suite_dir.name
        if not (suite.startswith("S") and suite[1:].isdigit()):
            continue
        for run_dir in sorted(p for p in suite_dir.iterdir() if p.is_dir()):
            attempt_files = sorted(run_dir.glob("attempt-*/result.json"))
            files = attempt_files or (
                [run_dir / "result.json"] if (run_dir / "result.json").is_file() else []
            )
            for file in files:
                try:
                    document = json.loads(file.read_text(encoding="utf-8"))
                except (OSError, json.JSONDecodeError):
                    continue
                if document.get("schema") not in (SCHEMA_RUN_RESULT, None):
                    continue
                # The aggregate run-level result.json only contributes when no
                # per-attempt result.json exists (checked when choosing files).
                if file.parent == run_dir and attempt_files:
                    continue
                rows.append(
                    {
                        "suite": suite,
                        "run_id": document.get("run_id") or run_dir.name,
                        "scenario_id": document.get("scenario_id")
                        or _scenario_from_run_id(run_dir.name),
                        "strategy": document.get("strategy")
                        or _strategy_from_run_id(run_dir.name),
                        "attempt": int(document.get("attempt", 1) or 1),
                        "status": document.get("status"),
                        "physical_layouts": document.get("physical_layouts"),
                        "provider_resources": _recorded_resources(document, file.parent),
                        "catalog_digest": document.get("catalog_digest"),
                        "input_digest": document.get("input_digest"),
                        "cost_ms": document.get("cost_ms"),
                        "planning_ms": document.get("planning_ms"),
                        "fallback_reason": document.get("fallback_reason"),
                        "rate_source": document.get("rate_source"),
                        "wait_source": document.get("wait_source"),
                        "oracle_pass": document.get("oracle_pass"),
                        "cleanup_ok": document.get("cleanup_ok"),
                        "workload": document.get("workload"),
                        "link": document.get("link"),
                        "assertions_ok": document.get("assertions_ok"),
                        "source_file": str(file),
                    }
                )
    return rows


def _scenario_from_run_id(run_id: str) -> str:
    """Extract ``S<n>-<nn>`` from a run id (``S1-03-single-r1`` or
    ``S9-00-ablate-...``)."""
    parts = run_id.split("-")
    if len(parts) >= 2 and parts[0].startswith("S") and parts[0][1:].isdigit():
        return f"{parts[0]}-{parts[1]}"
    return run_id


def _strategy_from_run_id(run_id: str) -> str | None:
    for strategy in sorted(STRATEGIES, key=len, reverse=True):
        if f"-{strategy}-r" in run_id or run_id.endswith("-" + strategy):
            return strategy
    return None


# ---------------------------------------------------------------------------
# Aggregation
# ---------------------------------------------------------------------------


def aggregate_tier_a(rows: list) -> dict:
    """Aggregate Tier A rows into per-strategy and per-scenario structures.

    Each row is one (scenario, strategy) execution.  When duplicate executions
    exist for a pair (e.g. repeated runs), the median cost is used and the
    planning times are pooled.
    """
    per_pair: dict[tuple[str, str], list] = {}
    for row in rows:
        key = (row.get("scenario_id"), row.get("strategy"))
        per_pair.setdefault(key, []).append(row)
    scenario_costs: dict[str, dict[str, float]] = {}
    strategy_planning: dict[str, list] = {strategy: [] for strategy in STRATEGIES}
    strategy_fallbacks: dict[str, int] = {strategy: 0 for strategy in STRATEGIES}
    strategy_complete: dict[str, int] = {strategy: 0 for strategy in STRATEGIES}
    strategy_total: dict[str, int] = {strategy: 0 for strategy in STRATEGIES}
    strategy_rate: dict[str, dict] = {strategy: {} for strategy in STRATEGIES}
    strategy_wait: dict[str, dict] = {strategy: {} for strategy in STRATEGIES}
    for (scenario_id, strategy), group in per_pair.items():
        if strategy == ORACLE:
            costs = [float(row["cost_ms"]) for row in group if row["status"] == "COMPLETE"]
            if costs:
                scenario_costs.setdefault(scenario_id, {})[ORACLE] = statistics.median(costs)
            continue
        if strategy not in STRATEGIES or scenario_id is None:
            continue
        strategy_total[strategy] += len(group)
        costs = []
        for row in group:
            if row.get("fallback_reason"):
                strategy_fallbacks[strategy] += 1
            if row.get("planning_ms") is not None:
                strategy_planning[strategy].append(float(row["planning_ms"]))
            if row.get("status") != "COMPLETE":
                continue
            strategy_complete[strategy] += 1
            if row.get("rate_source"):
                strategy_rate[strategy][row["rate_source"]] = (
                    strategy_rate[strategy].get(row["rate_source"], 0) + 1
                )
            if row.get("wait_source"):
                strategy_wait[strategy][row["wait_source"]] = (
                    strategy_wait[strategy].get(row["wait_source"], 0) + 1
                )
            if row.get("cost_ms") is not None and math.isfinite(float(row["cost_ms"])):
                costs.append(float(row["cost_ms"]))
        if costs:
            scenario_costs.setdefault(scenario_id, {})[strategy] = statistics.median(costs)
    return {
        "scenario_costs": scenario_costs,
        "planning": strategy_planning,
        "fallbacks": strategy_fallbacks,
        "complete": strategy_complete,
        "total": strategy_total,
        "rate_sources": strategy_rate,
        "wait_sources": strategy_wait,
    }


def aggregate_tier_b(rows: list, manifest: dict) -> dict:
    """Aggregate Tier B attempt results into per-(scenario, strategy) costs.

    Only runs whose scenario exists in the manifest contribute to scenario
    metrics.  A (scenario, strategy) cost is the median over COMPLETE attempts
    and repeats; planning_ms pools every COMPLETE attempt.  S9 rows are kept in
    a separate ablation table keyed by (base scenario, ablation).
    """
    by_id = {scenario["scenario_id"]: scenario for scenario in manifest["scenarios"]}
    s9_bases = {
        run["run_id"]: run["base_scenario_id"] for run in manifest.get("s9_runs", [])
    }
    s9_ablation = {run["run_id"]: run["ablation"] for run in manifest.get("s9_runs", [])}
    scenario_costs: dict[str, dict[str, list]] = {}
    planning: dict[str, list] = {strategy: [] for strategy in STRATEGIES}
    planning_by_suite: dict[str, list] = {}
    fallbacks: dict[str, int] = {strategy: 0 for strategy in STRATEGIES}
    complete: dict[str, int] = {strategy: 0 for strategy in STRATEGIES}
    total: dict[str, int] = {strategy: 0 for strategy in STRATEGIES}
    oracle_failures = []
    assertion_failures = []
    ablation_runs: dict[str, list] = {ablation: [] for ablation in ABLATIONS}
    for row in rows:
        suite = row["suite"]
        run_id = row["run_id"]
        scenario_id = row["scenario_id"]
        strategy = row["strategy"]
        if suite == "S9":
            ablation = s9_ablation.get(run_id)
            base = s9_bases.get(run_id, scenario_id)
            if ablation and row.get("status") == "COMPLETE" and row.get("cost_ms") is not None:
                ablation_runs[ablation].append(
                    {
                        "base_scenario_id": base,
                        "cost_ms": float(row["cost_ms"]),
                        "planning_ms": row.get("planning_ms"),
                        "run_id": run_id,
                    }
                )
            continue
        scenario = by_id.get(scenario_id)
        if scenario is None:
            continue
        if strategy not in STRATEGIES:
            continue
        total[strategy] += 1
        if row.get("status") != "COMPLETE":
            if row.get("oracle_pass") is False:
                oracle_failures.append(run_id)
            continue
        complete[strategy] += 1
        if row.get("fallback_reason"):
            fallbacks[strategy] += 1
        if row.get("assertions_ok") is False:
            assertion_failures.append(run_id)
        if row.get("planning_ms") is not None:
            planning[strategy].append(float(row["planning_ms"]))
            planning_by_suite.setdefault(suite, []).append(float(row["planning_ms"]))
        if row.get("cost_ms") is not None and math.isfinite(float(row["cost_ms"])):
            scenario_costs.setdefault(scenario_id, {}).setdefault(strategy, []).append(
                float(row["cost_ms"])
            )
    # Compare matched inputs, including when repeats use different prompts.
    # Ignore role names, which can differ for the same physical assignment.
    evidence = {}
    model_by_scenario = {}
    for row in rows:
        if row["suite"] == "S9" or row["status"] != "COMPLETE":
            continue
        sid = row["scenario_id"]
        if row["strategy"] not in scenario_costs.get(sid, {}):
            continue
        layouts = row.get("physical_layouts")
        digest = row.get("input_digest")
        scenario = by_id[sid]
        if "providers" in scenario:
            from run_qwen06b_spec295_suite import _provider_resources
            expected = {f"provider-{i}": _provider_resources(p, i, scenario["topology"]["link"])
                        for i, p in enumerate(scenario["providers"])}
            model = row.get("catalog_digest")
            if (not model or model != model_by_scenario.setdefault(sid, model)
                    or expected != row.get("provider_resources")):
                scenario_costs.pop(sid, None)
                continue
        if (not digest or not layouts or not all(layouts) or not row.get("oracle_pass")
                or not row.get("cleanup_ok") or not row.get("assertions_ok")
                or row.get("workload") != scenario.get("workload")
                or row.get("link") != scenario.get("topology", {}).get("link")):
            scenario_costs.pop(sid, None)
            continue
        physical = tuple(tuple(sorted((a[0], *a[2:]) for a in turn)) for turn in layouts)
        evidence.setdefault(sid, {}).setdefault(digest, {})[row["strategy"]] = physical
    for sid in list(scenario_costs):
        inputs = evidence.get(sid, {})
        if not inputs or any(set(plans) != set(scenario_costs[sid])
                             or len(set(plans.values())) < 2 for plans in inputs.values()):
            del scenario_costs[sid]
    collapsed = {
        scenario_id: {strategy: statistics.median(costs) for strategy, costs in strategies.items()}
        for scenario_id, strategies in scenario_costs.items()
    }
    return {
        "scenario_costs": collapsed,
        "planning": planning,
        "planning_by_suite": planning_by_suite,
        "fallbacks": fallbacks,
        "complete": complete,
        "total": total,
        "oracle_failures": sorted(set(oracle_failures)),
        "assertion_failures": sorted(set(assertion_failures)),
        "ablation_runs": ablation_runs,
        "manifest_scenarios": by_id,
    }


def compute_strategy_metrics(scenario_costs: dict) -> dict:
    """Compute oracle-best, per-strategy metrics and per-scenario regret."""
    oracle_costs = {}
    oracle_strategy = {}
    for scenario_id, strategies in scenario_costs.items():
        if not strategies:
            continue
        best_strategy = ORACLE if ORACLE in strategies else min(
            strategies, key=lambda name: (strategies[name], name))
        oracle_costs[scenario_id] = strategies[best_strategy]
        oracle_strategy[scenario_id] = best_strategy
    metrics = {}
    for strategy in STRATEGIES + (ORACLE,):
        costs = []
        regrets = []
        for scenario_id in sorted(scenario_costs):
            strategies = scenario_costs[scenario_id]
            oracle = oracle_costs[scenario_id]
            if strategy == ORACLE:
                cost = oracle
            else:
                cost = strategies.get(strategy)
            if cost is None:
                continue
            costs.append(cost)
            regret = regret_value(cost, oracle)
            if regret is not None:
                regrets.append(regret)
        metrics[strategy] = {
            "scenarios": len(costs),
            "cost": percentile_summary(costs),
            "regret": percentile_summary(regrets),
        }
    return {
        "oracle_costs": oracle_costs,
        "oracle_strategy": oracle_strategy,
        "metrics": metrics,
    }


def compute_regret_by_scenario(scenario_costs: dict, oracle_costs: dict) -> dict:
    out = {}
    for scenario_id in sorted(scenario_costs):
        oracle = oracle_costs.get(scenario_id)
        per_strategy = {}
        for strategy, cost in scenario_costs[scenario_id].items():
            regret = regret_value(cost, oracle)
            if regret is not None:
                per_strategy[strategy] = round(regret, 6)
        out[scenario_id] = per_strategy
    return out


def heldout_report(scenario_costs: dict, manifest: dict, oracle_costs: dict) -> dict:
    """Held-out generalization: only manifest rows with split heldout_test."""
    heldout_ids = [
        scenario["scenario_id"]
        for scenario in manifest["scenarios"]
        if scenario.get("split") == "heldout_test" or scenario.get("heldout") is True
    ]
    subset = {sid: scenario_costs[sid] for sid in heldout_ids if sid in scenario_costs}
    computed = compute_strategy_metrics(subset)
    report = {
        "heldout_scenarios": heldout_ids,
        "executed_heldout_scenarios": sorted(subset),
        "missing_heldout_scenarios": [sid for sid in heldout_ids if sid not in subset],
        "oracle_costs": computed["oracle_costs"],
        "oracle_strategy": computed["oracle_strategy"],
        "strategies": computed["metrics"],
    }
    joint = computed["metrics"].get("spec295-joint", {})
    comparisons = {}
    for baseline in S8_HELDOUT_STRATEGIES:
        if baseline == "spec295-joint":
            continue
        row = computed["metrics"].get(baseline, {})
        comparisons[baseline] = {
            "baseline_median_regret": row.get("regret", {}).get("median"),
            "joint_median_regret": joint.get("regret", {}).get("median"),
            "joint_p95_regret": joint.get("regret", {}).get("p95"),
            "baseline_p95_regret": row.get("regret", {}).get("p95"),
        }
    report["joint_vs_baseline"] = comparisons
    return report


def ablation_table(ablation_runs: dict, baseline_joint_costs: dict) -> list:
    """S9 ablation table: cost on each ablation's bases vs unablated S8 joint.

    ``baseline_joint_costs`` maps base scenario id -> cost of the unablated
    S8 ``spec295-joint`` run (from the S8 result set when available).  The
    delta is the mean over bases where both sides exist.
    """
    rows = []
    for ablation in ABLATIONS:
        runs = ablation_runs.get(ablation, [])
        if not runs:
            rows.append(
                {
                    "ablation": ablation,
                    "runs": 0,
                    "bases": 0,
                    "mean_cost_ms": None,
                    "mean_planning_ms": None,
                    "baseline_mean_cost_ms": None,
                    "delta_cost_ms": None,
                    "delta_percent": None,
                    "base_scenario_ids": [],
                }
            )
            continue
        costs = [run["cost_ms"] for run in runs]
        planning = [run["planning_ms"] for run in runs if run.get("planning_ms") is not None]
        pairs = [
            (run["cost_ms"], baseline_joint_costs[run["base_scenario_id"]])
            for run in runs
            if run["base_scenario_id"] in baseline_joint_costs
        ]
        baseline_cost = statistics.fmean(v for _, v in pairs) if pairs else None
        ablation_cost = statistics.fmean(v for v, _ in pairs) if pairs else None
        rows.append(
            {
                "ablation": ablation,
                "runs": len(runs),
                "bases": len({run["base_scenario_id"] for run in runs}),
                "mean_cost_ms": round(statistics.fmean(costs), 4),
                "mean_planning_ms": round(statistics.fmean(planning), 4) if planning else None,
                "baseline_mean_cost_ms": round(baseline_cost, 4) if baseline_cost is not None else None,
                "delta_cost_ms": (
                    round(ablation_cost - baseline_cost, 4) if pairs else None
                ),
                "delta_percent": (
                    round((ablation_cost - baseline_cost) / baseline_cost * 100.0, 3)
                    if pairs and baseline_cost
                    else None
                ),
                "base_scenario_ids": sorted({run["base_scenario_id"] for run in runs}),
            }
        )
    return rows


def phase_boundary_rows(tier_a_rows: list, scenario_costs: dict) -> list:
    """CSV rows: per strategy x network variable x bin -> mean cost/regret.

    Tier A dataset rows supply the factor values (bandwidth_mbps, delay_ms,
    loss_percent) per scenario; the results supply costs.  Bins: exact values
    for bandwidth (1000/200/50/10/5/2 Mbps), delay (0.5/2/10/25/50/100 ms) and
    loss (0/0.01/0.1/0.5/1/2/3 %).  ``regret`` is relative to the scenario's
    oracle-best over the executed strategies in the results set.
    """
    oracle_costs = {}
    for scenario_id, strategies in scenario_costs.items():
        if strategies:
            oracle_costs[scenario_id] = min(strategies.values())
    rows = []
    for variable in ("bandwidth_mbps", "delay_ms", "loss_percent"):
        for strategy in STRATEGIES:
            bins: dict = {}
            for scenario_id, scenario in tier_a_rows.items():
                strategies = scenario_costs.get(scenario_id, {})
                cost = strategies.get(strategy)
                if cost is None:
                    continue
                value = scenario["network"][variable]
                bins.setdefault(value, []).append((cost, oracle_costs.get(scenario_id)))
            for value in sorted(bins):
                pairs = bins[value]
                costs = [cost for cost, _ in pairs]
                regrets = [
                    regret_value(cost, oracle)
                    for cost, oracle in pairs
                    if oracle is not None
                ]
                rows.append(
                    {
                        "variable": variable,
                        "value": value,
                        "strategy": strategy,
                        "scenarios": len(pairs),
                        "mean_cost_ms": round(statistics.fmean(costs), 4),
                        "median_cost_ms": round(statistics.median(costs), 4),
                        "mean_regret": (
                            round(statistics.fmean(regrets), 6) if regrets else None
                        ),
                    }
                )
    return rows


# ---------------------------------------------------------------------------
# Output
# ---------------------------------------------------------------------------


def _fmt(value, digits=4):
    if value is None:
        return "-"
    if isinstance(value, float):
        return f"{value:.{digits}f}"
    return str(value)


def render_markdown(summary: dict) -> str:
    lines = []
    lines.append(f"# Spec 295 {summary['model']} tier analysis")
    lines.append("")
    lines.append(f"- Tier A result rows: {summary['tier_a']['rows']}")
    lines.append(
        f"- Tier A scenarios with costs: {summary['tier_a']['scenarios_with_costs']} "
        f"/ {summary['tier_a']['dataset_scenarios']}"
    )
    lines.append(f"- Tier B attempt rows: {summary['tier_b']['rows']}")
    lines.append(
        f"- Tier B scenarios with costs: {summary['tier_b']['scenarios_with_costs']} "
        f"/ {summary['tier_b']['manifest_scenarios']}"
    )
    search = summary["tier_a"]["search"]
    if search:
        lines.extend(["", "## Tier A against exhaustive enumeration", "",
                      "| split | feasible | false admits | false rejects | median regret | "
                      "P90 regret | service P90 regret | planning P95 (ms) |",
                      "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"])
        for group, counts in summary["tier_a"]["admission"].items():
            row = search[group]
            ratios = [row["regret"]["median"], row["regret"]["p90"], row["service_regret"]["p90"]]
            values = " | ".join("-" if x is None else f"{x:.3%}" for x in ratios)
            lines.append(f"| {group} | {counts['feasible']}/{counts['total']} | "
                         f"{counts['false_admit']} | {counts['false_reject']} | "
                         f"{values} | {row['planning_ms']['p95']} |")
        lines.extend(["", "Service regret excludes amortized preparation. Tier B compares "
                      "observed layouts with matched inputs."])
    for scope_name, scope in (("Tier A", summary["tier_a"]), ("Tier B", summary["tier_b"])):
        lines.append("")
        lines.append(f"## {scope_name} per-strategy metrics")
        lines.append("")
        lines.append(
            "| strategy | scenarios | cost mean | cost P50 | cost P95 | planning P50 | "
            "planning P95 | planning P99 | fallbacks |"
        )
        lines.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
        for strategy in STRATEGIES + (ORACLE,):
            row = scope["metrics"].get(strategy, {})
            cost = row.get("cost", {})
            plan = row.get("planning", {})
            lines.append(
                f"| {strategy} | {row.get('scenarios', 0)} | {_fmt(cost.get('mean'))} | "
                f"{_fmt(cost.get('p50'))} | {_fmt(cost.get('p95'))} | "
                f"{_fmt(plan.get('p50'))} | {_fmt(plan.get('p95'))} | "
                f"{_fmt(plan.get('p99'))} | {scope.get('fallbacks', {}).get(strategy, 0)} |"
            )
        lines.append("")
        lines.append("### Regret P50 / P95 / P99")
        lines.append("")
        lines.append("| strategy | regrets n | P50 | P95 | P99 | mean | max |")
        lines.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: |")
        for strategy in STRATEGIES + (ORACLE,):
            row = scope["metrics"].get(strategy, {}).get("regret", {})
            lines.append(
                f"| {strategy} | {row.get('count', 0)} | {_fmt(row.get('p50'), 6)} | "
                f"{_fmt(row.get('p95'), 6)} | {_fmt(row.get('p99'), 6)} | "
                f"{_fmt(row.get('mean'), 6)} | {_fmt(row.get('max'), 6)} |"
            )
    held = summary["tier_b"]["heldout"]
    lines.append("")
    lines.append("## S8 held-out generalization (heldout_test only)")
    lines.append("")
    lines.append(
        f"- Held-out scenarios: {len(held['heldout_scenarios'])}; executed: "
        f"{len(held['executed_heldout_scenarios'])}; missing: "
        f"{len(held['missing_heldout_scenarios'])}"
    )
    lines.append("")
    lines.append("| strategy | executed | regret P50 | regret P95 | regret max | cost mean |")
    lines.append("| --- | ---: | ---: | ---: | ---: | ---: |")
    for strategy in S8_HELDOUT_STRATEGIES:
        row = held["strategies"].get(strategy, {})
        regret = row.get("regret", {})
        lines.append(
            f"| {strategy} | {row.get('scenarios', 0)} | {_fmt(regret.get('p50'), 6)} | "
            f"{_fmt(regret.get('p95'), 6)} | {_fmt(regret.get('max'), 6)} | "
            f"{_fmt(row.get('cost', {}).get('mean'))} |"
        )
    lines.append("")
    lines.append("## S9 ablation table")
    lines.append("")
    lines.append(
        "| ablation | runs | bases | mean cost ms | baseline mean cost ms | "
        "delta ms | delta % | planning mean ms |"
    )
    lines.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
    for row in summary["tier_b"]["s9_ablations"]:
        lines.append(
            f"| {row['ablation']} | {row['runs']} | {row['bases']} | "
            f"{_fmt(row['mean_cost_ms'])} | {_fmt(row['baseline_mean_cost_ms'])} | "
            f"{_fmt(row['delta_cost_ms'])} | {_fmt(row['delta_percent'], 3)} | "
            f"{_fmt(row['mean_planning_ms'])} |"
        )
    lines.append("")
    lines.append("## Phase-boundary CSV")
    lines.append("")
    lines.append(
        f"- rows: {len(summary['phase_boundary'])}; written to phase-boundary.csv "
        "(columns: variable, value, strategy, scenarios, mean_cost_ms, "
        "median_cost_ms, mean_regret)"
    )
    lines.append("")
    return "\n".join(lines) + "\n"


def write_outputs(output_dir: Path, summary: dict, boundary_rows: list) -> None:
    output_dir = Path(output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)
    (output_dir / "summary.json").write_text(
        json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    (output_dir / "report.md").write_text(render_markdown(summary), encoding="utf-8")
    with (output_dir / "phase-boundary.csv").open("w", encoding="utf-8", newline="") as handle:
        writer = csv.DictWriter(
            handle,
            fieldnames=[
                "variable",
                "value",
                "strategy",
                "scenarios",
                "mean_cost_ms",
                "median_cost_ms",
                "mean_regret",
            ],
        )
        writer.writeheader()
        for row in boundary_rows:
            writer.writerow(row)


# ---------------------------------------------------------------------------
# Main analysis
# ---------------------------------------------------------------------------


def _spearman(pairs):
    """Correlation of average ranks, including ties. Constant columns have no rank signal."""
    if len(pairs) < 3:
        return None

    def centered_ranks(values):
        positions = {}
        for i, value in enumerate(sorted(values)):
            positions.setdefault(value, []).append(i)
        center = (len(values) - 1) / 2
        means = {v: statistics.fmean(indices) - center for v, indices in positions.items()}
        return [means[v] for v in values]

    x, y = (centered_ranks(column) for column in zip(*pairs))
    denom = math.sqrt(sum(v * v for v in x) * sum(v * v for v in y))
    return sum(a * b for a, b in zip(x, y)) / denom if denom else None


def search_quality(rows, dataset):
    """Keep failures, held-out results and service-only regret visible."""
    joint = {}
    references = {}
    for row in rows:
        if "oracle_feasible_count" not in row or row["strategy"] not in ("spec295-joint", ORACLE):
            continue
        key = row["scenario_id"]
        target = references if row["strategy"] == ORACLE else joint
        if key in target or key not in dataset or row["split"] != dataset[key]["split"]:
            raise ValueError(f"mismatched or repeated study point {key}")
        target[key] = row
    if joint.keys() != references.keys():
        raise ValueError("missing joint or reference decision")
    if not joint:
        return {}
    result = {}
    for group in ["all"] + sorted({r["split"] for r in joint.values()}):
        sample = {k: v for k, v in joint.items() if group == "all" or v["split"] == group}
        valid = {k: v for k, v in sample.items() if v["status"] == "COMPLETE"
                 and references[k]["status"] == "COMPLETE"}
        regret = {k: regret_value(v["cost_ms"], references[k]["cost_ms"])
                  for k, v in valid.items()}
        service = {k: regret_value(v["service_ms"], references[k]["service_ms"])
                   for k, v in valid.items()}
        selected = [v["skeleton"] for v in valid.values()]
        ranks = [_spearman(v.get("candidate_scores", [])) for v in valid.values()]
        effects = {}
        for name in sorted({k for v in valid.values() for k in v.get("ablation_costs_ms", {})}):
            matched, unavailable = [], 0
            for key, v in valid.items():
                costs = v.get("ablation_costs_ms", {})
                if name not in costs:
                    continue
                if costs[name] is None:
                    unavailable += 1
                else:
                    matched.append((costs[name] - v["cost_ms"]) / v["service_ms"])
            if matched or unavailable:
                effects[name] = dict(unavailable=unavailable,
                                     relative_service_change=percentile_summary(matched))
        result[group] = dict(
            within_candidate_spearman=percentile_summary(ranks), ablations=effects,
            total=len(sample), accepted=len(valid), selected=_count_values(selected),
            exhaustive_optimum_retained=sum(
                math.isclose(v["best_retained_ms"], references[k]["cost_ms"], abs_tol=1e-6)
                for k, v in valid.items()),
            search_timeout=sum(v["budget_exhausted"] for v in sample.values()),
            parity_errors=sum(not v["lease_charge_parity"] for v in sample.values()),
            planning_ms=percentile_summary(v["planning_ms"] for v in sample.values()),
            regret=percentile_summary(regret.values()),
            coverage_regret=percentile_summary(
                regret_value(v["best_retained_ms"], references[k]["cost_ms"])
                for k, v in valid.items()),
            ranking_regret=percentile_summary(
                regret_value(v["cost_ms"], v["best_retained_ms"]) for v in valid.values()),
            service_regret=percentile_summary(service.values()),
            service_spearman_across_scenarios=_spearman(
                [(v["predicted_service_ms"], v["service_ms"]) for v in valid.values()]),
            worst_service=sorted(service.items(), key=lambda kv: -kv[1])[:5])
    changes = {}
    for sid, left in joint.items():
        if not sid.startswith(("capacity-", "hetero-")) or not sid.endswith("-0"):
            continue
        right = joint.get(sid[:-1] + "1")
        if right is None:
            continue
        suite = dataset[sid]["suite"]
        entry = changes.setdefault(suite, dict(pairs=0, admission=0, layout=0, placement_only=0))
        entry["pairs"] += 1
        if left["status"] != right["status"]:
            entry["admission"] += 1
        elif left["status"] == "COMPLETE":
            a, b = left["layout"], right["layout"]
            if any(a[k] != b[k] for k in ("degrees", "ends", "second_weight")):
                entry["layout"] += 1
            elif a["providers"] != b["providers"]:
                entry["placement_only"] += 1
    result["paired_changes"] = changes
    result["missing"] = len(dataset) - len(joint)
    return result


def admission_summary(rows):
    summary = {}
    for row in rows:
        if row["strategy"] != "spec295-joint" or "oracle_feasible_count" not in row:
            continue
        key = row["split"]
        for group in (key, "all"):
            counts = summary.setdefault(group, dict(total=0, feasible=0, false_reject=0,
                                                   false_admit=0, expired=0, no_solution=0))
            counts["total"] += 1
            if row["oracle_feasible_count"]:
                counts["feasible"] += 1
                counts["false_reject"] += not row["candidate_count"]
            else:
                counts["no_solution"] += 1
            counts["false_admit"] += row["fallback_reason"] == "FALSE_ADMIT"
            counts["expired"] += row["fallback_reason"] == "EXPIRED_LINKS"
    return summary


def analyze(
    *,
    tier_a_dataset: Path,
    manifest_path: Path,
    tier_a_results: Path | None,
    tier_b_results: Path | None,
    output_dir: Path,
    model: str = "Qwen3-0.6B",
) -> dict:
    tier_a_dataset_rows = load_tier_a_dataset(tier_a_dataset)
    manifest = load_manifest(manifest_path)
    tier_a_rows = load_tier_a_results(tier_a_results) if tier_a_results else []
    tier_b_rows = load_tier_b_results(tier_b_results) if tier_b_results else []

    tier_a_agg = aggregate_tier_a(tier_a_rows)
    tier_a_computed = compute_strategy_metrics(tier_a_agg["scenario_costs"])
    tier_a_metrics = {}
    for strategy in STRATEGIES + (ORACLE,):
        base = tier_a_computed["metrics"][strategy]
        tier_a_metrics[strategy] = {
            "scenarios": base["scenarios"],
            "cost": base["cost"],
            "regret": base["regret"],
            "planning": percentile_summary(tier_a_agg["planning"].get(strategy, [])),
        }

    tier_b_agg = aggregate_tier_b(tier_b_rows, manifest)
    tier_b_computed = compute_strategy_metrics(tier_b_agg["scenario_costs"])
    tier_b_metrics = {}
    for strategy in STRATEGIES + (ORACLE,):
        base = tier_b_computed["metrics"][strategy]
        tier_b_metrics[strategy] = {
            "scenarios": base["scenarios"],
            "cost": base["cost"],
            "regret": base["regret"],
            "planning": percentile_summary(tier_b_agg["planning"].get(strategy, [])),
        }
    held = heldout_report(tier_b_agg["scenario_costs"], manifest,
                          tier_b_computed["oracle_costs"])
    held_ids = set(held["heldout_scenarios"])
    if held_ids:
        held["strategies"] = {
            strategy: row
            for strategy, row in compute_strategy_metrics(
                {sid: costs for sid, costs in tier_b_agg["scenario_costs"].items() if sid in held_ids}
            )["metrics"].items()
            if strategy in S8_HELDOUT_STRATEGIES or strategy == ORACLE
        }
    s9_base_ids = {run["base_scenario_id"] for run in manifest.get("s9_runs", [])}
    baseline_joint = {
        scenario_id: strategies["spec295-joint"]
        for scenario_id, strategies in tier_b_agg["scenario_costs"].items()
        if "spec295-joint" in strategies and scenario_id in s9_base_ids
    }
    ablations = ablation_table(tier_b_agg["ablation_runs"], baseline_joint)

    boundary_rows = phase_boundary_rows(tier_a_dataset_rows, tier_a_agg["scenario_costs"])
    summary = {
        "schema": "ndnsf-spec295-analysis-v1",
        "model": model,
        "inputs": {
            "tier_a_dataset": str(tier_a_dataset),
            "manifest": str(manifest_path),
            "tier_a_results": str(tier_a_results) if tier_a_results else None,
            "tier_b_results": str(tier_b_results) if tier_b_results else None,
        },
        "tier_a": {
            "rows": len(tier_a_rows),
            "admission": admission_summary(tier_a_rows),
            "search": search_quality(tier_a_rows, tier_a_dataset_rows),
            "dataset_scenarios": len(tier_a_dataset_rows),
            "scenarios_with_costs": len(tier_a_agg["scenario_costs"]),
            "metrics": tier_a_metrics,
            "fallbacks": tier_a_agg["fallbacks"],
            "complete": tier_a_agg["complete"],
            "total": tier_a_agg["total"],
            "rate_sources": tier_a_agg["rate_sources"],
            "wait_sources": tier_a_agg["wait_sources"],
            "regret_by_scenario": compute_regret_by_scenario(
                tier_a_agg["scenario_costs"], tier_a_computed["oracle_costs"]
            ),
            "oracle_strategy_counts": _count_values(tier_a_computed["oracle_strategy"]),
        },
        "tier_b": {
            "rows": len(tier_b_rows),
            "manifest_scenarios": len(manifest["scenarios"]),
            "scenarios_with_costs": len(tier_b_agg["scenario_costs"]),
            "metrics": tier_b_metrics,
            "fallbacks": tier_b_agg["fallbacks"],
            "complete": tier_b_agg["complete"],
            "total": tier_b_agg["total"],
            "planning_by_suite": {
                suite: percentile_summary(values)
                for suite, values in sorted(tier_b_agg["planning_by_suite"].items())
            },
            "oracle_failures": tier_b_agg["oracle_failures"],
            "assertion_failures": tier_b_agg["assertion_failures"],
            "heldout": held,
            "s9_ablations": ablations,
            "regret_by_scenario": compute_regret_by_scenario(
                tier_b_agg["scenario_costs"], tier_b_computed["oracle_costs"]
            ),
        },
        "phase_boundary": boundary_rows,
    }
    write_outputs(output_dir, summary, boundary_rows)
    return summary


def _count_values(values) -> dict:
    counts: dict = {}
    for value in values:
        counts[value] = counts.get(value, 0) + 1
    return counts


# ---------------------------------------------------------------------------
# Self-test
# ---------------------------------------------------------------------------


def _self_test() -> int:
    """Synthesize a tiny Tier A results JSONL + Tier B result dirs and check."""
    with tempfile.TemporaryDirectory(prefix="spec295-analyze-selftest-") as tmp:
        root = Path(tmp)
        dataset_dir = root / "dataset"
        dataset_dir.mkdir()
        manifest = {
            "schema": "ndnsf-spec295-tier-b-manifest-v1",
            "seed": 20261227,
            "planned_boots": 600,
            "scenarios": [
                {
                    "scenario_id": "S8-00",
                    "suite": "S8",
                    "split": "calibration",
                    "heldout": False,
                    "strategies": ["single", "pp-equal", "spec295-joint"],
                    "repeats": 2,
                    "topology": {"providers": 3},
                },
                {
                    "scenario_id": "S8-01",
                    "suite": "S8",
                    "split": "heldout_test",
                    "heldout": True,
                    "strategies": list(S8_HELDOUT_STRATEGIES),
                    "repeats": 2,
                    "topology": {"providers": 3},
                },
            ],
            "s9_runs": [
                {
                    "run_id": "S9-00-ablate-cold-capacity",
                    "base_scenario_id": "S8-00",
                    "suite": "S9",
                    "ablation": "ablate-cold-capacity",
                    "layout": "adaptive-joint",
                    "strategy": "spec295-joint",
                    "strategies": ["spec295-joint"],
                    "repeats": 1,
                },
                {
                    "run_id": "S9-00-ablate-joint-dp",
                    "base_scenario_id": "S8-00",
                    "suite": "S9",
                    "ablation": "ablate-joint-dp",
                    "layout": "pp-equal",
                    "strategy": "pp-equal",
                    "strategies": ["pp-equal"],
                    "repeats": 1,
                },
            ],
        }
        (dataset_dir / "tier-b-minindn-manifest.json").write_text(json.dumps(manifest))
        tier_a_dataset = [
            {
                "schema": "ndnsf-spec295-scenario-sample-v1",
                "scenario_id": "tierA-0000",
                "suite": "S1",
                "split": "calibration",
                "network": {"bandwidth_mbps": 1000, "delay_ms": 0.5, "loss_percent": 0},
            },
            {
                "schema": "ndnsf-spec295-scenario-sample-v1",
                "scenario_id": "tierA-0001",
                "suite": "S1",
                "split": "validation",
                "network": {"bandwidth_mbps": 10, "delay_ms": 25, "loss_percent": 2},
            },
        ]
        tier_a_path = dataset_dir / "tier-a-2000.jsonl"
        tier_a_path.write_text(
            "\n".join(json.dumps(row) for row in tier_a_dataset) + "\n"
        )

        # Tier A results: 2 scenarios x 3 strategies, oracle is single at 100/200.
        tier_a_result_rows = [
            # scenario 0: single=100, pp-equal=120, joint=110 -> oracle=100
            {"schema": SCHEMA_TIER_A_RESULT, "scenario_id": "tierA-0000",
             "strategy": "single", "status": "COMPLETE", "cost_ms": 100.0,
             "planning_ms": 2.0, "fallback_reason": None, "rate_source": "ACTIVE_PROBE_GOODPUT",
             "wait_source": "offer_estimated_wait_ms"},
            {"schema": SCHEMA_TIER_A_RESULT, "scenario_id": "tierA-0000",
             "strategy": "pp-equal", "status": "COMPLETE", "cost_ms": 120.0,
             "planning_ms": 4.0, "fallback_reason": None, "rate_source": None,
             "wait_source": None},
            {"schema": SCHEMA_TIER_A_RESULT, "scenario_id": "tierA-0000",
             "strategy": "spec295-joint", "status": "COMPLETE", "cost_ms": 110.0,
             "planning_ms": 6.0, "fallback_reason": None, "rate_source": "PROBE_SPAN_GOODPUT",
             "wait_source": "calibrated_queue_bound"},
            # scenario 1: single=200, pp-equal=250, joint=210 -> oracle=200
            {"schema": SCHEMA_TIER_A_RESULT, "scenario_id": "tierA-0001",
             "strategy": "single", "status": "COMPLETE", "cost_ms": 200.0,
             "planning_ms": 3.0, "fallback_reason": None, "rate_source": None,
             "wait_source": None},
            {"schema": SCHEMA_TIER_A_RESULT, "scenario_id": "tierA-0001",
             "strategy": "pp-equal", "status": "COMPLETE", "cost_ms": 250.0,
             "planning_ms": 5.0, "fallback_reason": "QUEUE_WAIT_UNKNOWN",
             "rate_source": None, "wait_source": None},
            {"schema": SCHEMA_TIER_A_RESULT, "scenario_id": "tierA-0001",
             "strategy": "spec295-joint", "status": "COMPLETE", "cost_ms": 210.0,
             "planning_ms": 7.0, "fallback_reason": None, "rate_source": "DATA_FETCH",
             "wait_source": "calibrated_queue_bound"},
            # a FAILED row must not contribute cost
            {"schema": SCHEMA_TIER_A_RESULT, "scenario_id": "tierA-0000",
             "strategy": "v4-legacy", "status": "FAILED", "cost_ms": None,
             "planning_ms": None, "fallback_reason": "BASELINE_FALLBACK",
             "rate_source": None, "wait_source": None},
        ]
        tier_a_results = root / "tier-a-results.jsonl"
        tier_a_results.write_text(
            "\n".join(json.dumps(row) for row in tier_a_result_rows) + "\n"
        )

        # Tier B results: S8-00 (no heldout) and S8-01 (heldout_test) + S9.
        tier_b_root = root / "tier-b"
        def write_result(suite, run_id, scenario_id, strategy, attempt, status,
                         cost_ms, planning_ms, **extra):
            directory = tier_b_root / suite / run_id / f"attempt-{attempt}"
            directory.mkdir(parents=True, exist_ok=True)
            document = {
                "schema": SCHEMA_RUN_RESULT,
                "suite": suite,
                "run_id": run_id,
                "scenario_id": scenario_id,
                "strategy": strategy,
                "attempt": attempt,
                "status": status,
                "cost_ms": cost_ms,
                "planning_ms": planning_ms,
                "fallback_reason": None,
                "rate_source": None,
                "wait_source": None,
                "input_digest": run_id.rsplit("-", 1)[-1],
                "physical_layouts": [[["provider-0", "role", 0, 28, 0]]]
                    if strategy == "single" else [[["provider-0", "a", 0, 14, 0],
                                                   ["provider-1", "b", 14, 28, 0]]],
                "oracle_pass": status == "COMPLETE",
                "cleanup_ok": True,
                "assertions_ok": True,
            }
            document.update(extra)
            (directory / "result.json").write_text(json.dumps(document))

        # S8-00: single 100, 110; pp-equal 130, 130; joint 90, 90.
        write_result("S8", "S8-00-single-r1", "S8-00", "single", 1, "COMPLETE", 100.0, 2.0)
        write_result("S8", "S8-00-single-r2", "S8-00", "single", 1, "COMPLETE", 110.0, 4.0)
        write_result("S8", "S8-00-pp-equal-r1", "S8-00", "pp-equal", 1, "COMPLETE", 130.0, 3.0)
        write_result("S8", "S8-00-pp-equal-r2", "S8-00", "pp-equal", 1, "COMPLETE", 130.0, 5.0)
        write_result("S8", "S8-00-spec295-joint-r1", "S8-00", "spec295-joint", 1, "COMPLETE", 90.0, 8.0)
        write_result("S8", "S8-00-spec295-joint-r2", "S8-00", "spec295-joint", 1, "COMPLETE", 90.0, 10.0)
        # S8-01 heldout: single 100, pp-equal 120, pp-3-equal 140,
        # tp-2-sym 130, v4-legacy 150, joint 105 -> oracle 100.
        heldout_costs = {
            "single": 100.0,
            "pp-equal": 120.0,
            "pp-3-equal": 140.0,
            "tp-2-sym": 130.0,
            "v4-legacy": 150.0,
            "spec295-joint": 105.0,
        }
        for strategy, cost in heldout_costs.items():
            write_result("S8", f"S8-01-{strategy}-r1", "S8-01", strategy, 1,
                         "COMPLETE", cost, 5.0)
            write_result("S8", f"S8-01-{strategy}-r2", "S8-01", strategy, 1,
                         "COMPLETE", cost, 7.0)
        # S9 ablations on S8-00.
        write_result("S9", "S9-00-ablate-cold-capacity", "S8-00", "spec295-joint", 1,
                     "COMPLETE", 180.0, 9.0)
        write_result("S9", "S9-00-ablate-joint-dp", "S8-00", "pp-equal", 1,
                     "COMPLETE", 130.0, 6.0)

        output_dir = root / "analysis"
        summary = analyze(
            tier_a_dataset=tier_a_path,
            manifest_path=dataset_dir / "tier-b-minindn-manifest.json",
            tier_a_results=tier_a_results,
            tier_b_results=tier_b_root,
            output_dir=output_dir,
        )
        failures = []

        def check(condition, message):
            if not condition:
                failures.append(message)

        # --- percentile helper: nearest rank ---
        check(percentile([], 50) is None, "empty percentile must be None")
        check(percentile([10.0], 50) == 10.0, "single value percentile")
        check(percentile([1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0], 50) == 5.0,
              "P50 nearest rank")
        check(percentile([1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0], 95) == 10.0,
              "P95 nearest rank")
        check(percentile([1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0], 99) == 10.0,
              "P99 nearest rank")
        check(percentile([100.0, 200.0], 50) == 100.0, "P50 of two values")
        check(percentile([1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0], 90) == 10.0,
              "P90 nearest rank on 11 values")

        # --- Tier A ---
        ta = summary["tier_a"]
        check(ta["rows"] == 7, "tier a row count")
        check(ta["scenarios_with_costs"] == 2, "tier a scenarios with costs")
        check(ta["complete"]["v4-legacy"] == 0 and ta["total"]["v4-legacy"] == 1,
              "failed row must not count as complete")
        check(ta["fallbacks"]["pp-equal"] == 1, "fallback count")
        # oracle = single on both scenarios: 100 and 200.
        single = ta["metrics"]["single"]
        pp = ta["metrics"]["pp-equal"]
        joint = ta["metrics"]["spec295-joint"]
        oracle = ta["metrics"][ORACLE]
        check(single["scenarios"] == 2, "single scenario count")
        check(oracle["scenarios"] == 2, "oracle scenario count")
        check(oracle["cost"]["mean"] == 150.0, "oracle mean cost")
        # single regret: (100-100)/100=0, (200-200)/200=0
        check(single["regret"]["p50"] == 0.0 and single["regret"]["p95"] == 0.0,
              "single regret must be zero")
        # pp-equal regret: (120-100)/100=0.2, (250-200)/200=0.25
        check(abs(pp["regret"]["p50"] - 0.2) < 1e-9, "pp-equal regret P50")
        check(abs(pp["regret"]["p95"] - 0.25) < 1e-9, "pp-equal regret P95")
        # joint regret: (110-100)/100=0.1, (210-200)/200=0.05; nearest-rank
        # P50 of two values is the lower (0.05), P95 is the upper (0.1).
        check(abs(joint["regret"]["p50"] - 0.05) < 1e-9, "joint regret P50")
        check(abs(joint["regret"]["p95"] - 0.1) < 1e-9, "joint regret P95")
        # planning: single [2,3], pp [4,5], joint [6,7]
        check(single["planning"]["p50"] == 2.0 and single["planning"]["p95"] == 3.0,
              "single planning percentiles")
        check(joint["planning"]["p50"] == 6.0 and joint["planning"]["p95"] == 7.0,
              "joint planning percentiles")
        check(ta["rate_sources"]["spec295-joint"] == {"PROBE_SPAN_GOODPUT": 1, "DATA_FETCH": 1},
              "joint rate sources")
        check(ta["wait_sources"]["spec295-joint"] == {"calibrated_queue_bound": 2},
              "joint wait sources")
        check(sum(ta["oracle_strategy_counts"].values()) == 2, "oracle strategy counts")

        # --- Tier B ---
        tb = summary["tier_b"]
        check(tb["rows"] == 20, "tier b attempt rows")
        check(tb["scenarios_with_costs"] == 2, "tier b scenarios with costs")
        # S8-00: median single (100,110)->100, pp 130, joint 90 -> oracle 90.
        single = tb["metrics"]["single"]
        pp = tb["metrics"]["pp-equal"]
        joint = tb["metrics"]["spec295-joint"]
        check(abs(tb["metrics"][ORACLE]["cost"]["mean"] - 95.0) < 1e-9,
              "tier b oracle mean")
        # S8-00 single pools attempts 100 and 110 -> median 105; oracle is
        # joint 90.  Regrets: (105-90)/90=1/6 and (100-100)/100=0.
        # nearest-rank P50 = 0.0; P95 = 1/6.
        # Per-strategy cost pools both scenarios' medians: S8-00 single 105
        # (median of 100/110) and S8-01 single 100 -> median 102.5.
        check(abs(single["cost"]["median"] - 102.5) < 1e-9, "tier b single median cost")
        check(abs(single["regret"]["p50"] - 0.0) < 1e-9, "tier b single regret P50")
        check(abs(single["regret"]["p95"] - (15.0 / 90.0)) < 1e-6, "tier b single regret P95")
        # joint regret: S8-00 (90-90)/90=0, S8-01 (105-100)/100=0.05
        check(abs(joint["regret"]["p50"] - 0.0) < 1e-9, "tier b joint regret P50")
        check(abs(joint["regret"]["p95"] - 0.05) < 1e-9, "tier b joint regret P95")
        # pp-equal regret: S8-00 (130-90)/90=0.444444, S8-01 (120-100)/100=0.2
        check(abs(pp["regret"]["p50"] - 0.2) < 1e-9, "tier b pp-equal regret P50")
        check(abs(pp["regret"]["p95"] - (40.0 / 90.0)) < 1e-6, "tier b pp-equal regret P95")
        # planning pooled over 2 attempts x 2 repeats x 1 scenario: single [2,4,5,7]
        check(single["planning"]["count"] == 4, "tier b single planning count")
        check(abs(single["planning"]["p50"] - 4.0) < 1e-9, "tier b single planning P50")
        check(abs(single["planning"]["p95"] - 7.0) < 1e-9, "tier b single planning P95")
        # S8: 2 runs x 1 attempt x (single, pp-equal, joint) planning rows = 6,
        # plus S8-01 6 strategies x 2 repeats = 12 -> 18.
        check(tb["planning_by_suite"]["S8"]["count"] == 18, "tier b planning by suite")
        # --- held-out: only S8-01 ---
        held = tb["heldout"]
        check(held["heldout_scenarios"] == ["S8-01"], "heldout id set")
        check(held["executed_heldout_scenarios"] == ["S8-01"], "heldout executed set")
        check(held["missing_heldout_scenarios"] == [], "heldout missing set")
        for strategy, cost in heldout_costs.items():
            expected = (cost - 100.0) / 100.0
            got = held["strategies"][strategy]["regret"]["p50"]
            check(abs(got - expected) < 1e-9, f"heldout regret {strategy}: {got} != {expected}")
        check(
            held["strategies"]["spec295-joint"]["regret"]["p50"]
            < held["strategies"]["pp-equal"]["regret"]["p50"],
            "joint must beat pp-equal on heldout regret",
        )
        check(held["joint_vs_baseline"]["single"]["joint_median_regret"] == 0.05,
              "joint_vs_baseline single joint median")
        # --- S9 ablations ---
        ablations = {row["ablation"]: row for row in tb["s9_ablations"]}
        check(len(tb["s9_ablations"]) == len(ABLATIONS), "ablation table covers all five")
        cold = ablations["ablate-cold-capacity"]
        check(cold["runs"] == 1 and cold["bases"] == 1, "cold ablation counts")
        check(cold["mean_cost_ms"] == 180.0, "cold ablation cost")
        check(cold["baseline_mean_cost_ms"] == 90.0, "cold ablation baseline cost")
        check(cold["delta_cost_ms"] == 90.0, "cold ablation delta")
        check(cold["delta_percent"] == 100.0, "cold ablation delta percent")
        jdp = ablations["ablate-joint-dp"]
        check(jdp["mean_cost_ms"] == 130.0 and jdp["baseline_mean_cost_ms"] == 90.0,
              "joint-dp ablation baseline/delta")
        empty = ablations["ablate-cpu-v2"]
        check(empty["runs"] == 0 and empty["mean_cost_ms"] is None, "empty ablation row")
        # --- phase-boundary CSV ---
        boundary = {(row["variable"], row["value"], row["strategy"]): row
                    for row in summary["phase_boundary"]}
        check(boundary[("bandwidth_mbps", 1000, "single")]["mean_cost_ms"] == 100.0,
              "phase boundary single 1000Mbps")
        check(boundary[("bandwidth_mbps", 10, "pp-equal")]["mean_cost_ms"] == 250.0,
              "phase boundary pp-equal 10Mbps")
        check(boundary[("bandwidth_mbps", 10, "single")]["mean_regret"] == 0.0,
              "phase boundary single 10Mbps regret")
        check(boundary[("loss_percent", 2, "spec295-joint")]["mean_regret"] == 0.05,
              "phase boundary joint 2% loss regret")
        # --- written outputs ---
        check((output_dir / "summary.json").is_file(), "summary.json written")
        check((output_dir / "report.md").is_file(), "report.md written")
        check((output_dir / "phase-boundary.csv").is_file(), "phase-boundary.csv written")
        report_text = (output_dir / "report.md").read_text()
        check("S8 held-out generalization" in report_text, "report has heldout section")
        check("S9 ablation table" in report_text, "report has ablation section")
        # JSON round-trips
        reloaded = json.loads((output_dir / "summary.json").read_text())
        check(reloaded["tier_a"]["metrics"]["single"]["regret"]["p50"] == 0.0,
              "summary json round-trip")

        if failures:
            for failure in failures:
                print(f"SELF-TEST FAIL: {failure}", file=sys.stderr)
            return 1
        print(
            "SELF-TEST PASS: Tier A/B metrics, oracle-best regret, "
            "P50/P95/P99 (nearest rank), S8 held-out isolation, S9 ablations, "
            "phase-boundary CSV and report outputs verified."
        )
        print(
            f"  Tier A: oracle mean={ta['metrics'][ORACLE]['cost']['mean']} "
            f"joint regret p50={joint['regret']['p50']} "
            f"single regret p50={single['regret']['p50']}"
        )
        print(
            f"  Tier B: heldout={held['heldout_scenarios']} "
            f"joint heldout regret p50="
            f"{held['strategies']['spec295-joint']['regret']['p50']} "
            f"single={held['strategies']['single']['regret']['p50']} "
            f"ablations={len(tb['s9_ablations'])}"
        )
        return 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def analyze_hetero(dataset_path, results_path, calibration_path):
    """Require complete, matching rows from one experiment before publishing metrics."""
    dataset = load_tier_a_dataset(dataset_path)
    rows = load_tier_a_results(results_path)
    modes = {r["simulated_ranks"] for r in rows}
    if not dataset or len(modes) != 1:
        raise ValueError("empty dataset or mixed rank studies")
    required = {"single", "pp-equal", "pp-3-equal", "pp-4-equal", ORACLE, "spec295-joint"}
    if True in modes:
        required.update(["tp-2-sym", "tp-2-asym"])
    groups = {sid: {} for sid in dataset}
    for row in rows:
        sid, strategy = row["scenario_id"], row["strategy"]
        if (sid not in dataset or strategy in groups[sid] or strategy not in required
                or row["split"] != dataset[sid]["split"]):
            raise ValueError(f"unexpected or repeated strategy at {sid}")
        groups[sid][strategy] = row
        if row["status"] == "COMPLETE":
            if (not all(math.isfinite(row[k]) and row[k] > 0 for k in ("cost_ms", "service_ms"))
                    or not math.isclose(row["cost_ms"], row["service_ms"] +
                                        row["amortized_prepare_ms"], abs_tol=1e-6)):
                raise ValueError(f"invalid preparation or service time at {sid}")
    counts = {}
    scopes = {}
    for sid, group in groups.items():
        if group.keys() != required:
            raise ValueError(f"incomplete comparison at {sid}")
        chosen, oracle = group["spec295-joint"], group[ORACLE]
        if chosen["status"] != "COMPLETE":
            continue
        if (oracle["status"] == "COMPLETE" and not
                oracle["cost_ms"] - 1e-5 <= chosen["best_retained_ms"] <= chosen["cost_ms"] + 1e-5):
            raise ValueError(f"inconsistent optimum at {sid}")
        devices = [dataset[sid]["resources"][i]["backend"] for i in chosen["layout"]["providers"]]
        key = chosen["skeleton"] + "/" + "+".join(d.split("-")[-1] for d in devices)
        counts[key] = counts.get(key, 0) + 1
        scope = scopes.setdefault(dataset[sid]["split"], {"mixed": 0, "also_single": 0,
                                                         "single_savings": []})
        if len(set(devices)) > 1:
            scope["mixed"] += 1
            if group["single"]["status"] == "COMPLETE":
                scope["also_single"] += 1
                scope["single_savings"].append(1 - chosen["cost_ms"] / group["single"]["cost_ms"])
    for scope in scopes.values():
        scope["single_savings"] = percentile_summary(scope["single_savings"])
    return dict(schema="spec295-hetero-results-v2", mixed_vs_single=scopes, simulated_ranks=True in modes,
                sha256={p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                        for p in (dataset_path, results_path, calibration_path)},
                scope="simulation only, GPU timings extrapolated from 0.6B",
                units="ratios as fractions, times in ms",
                reference="regret and coverage vs exhaustive, ranking vs best retained, "
                          "service vs service component of total-cost optimum",
                admission=admission_summary(rows), selected=counts,
                quality=search_quality(rows, dataset))


def _check_training_action(entry, count, turns):
    action = entry["action"]
    ids, ends, degrees = (action[k] for k in ("providers", "ends", "degrees"))
    if (not ends or len(ends) != len(degrees) or ends[-1] != 64 or
            any(x >= y for x, y in zip([0] + ends, ends)) or
            not all(1 <= k <= 4 for k in degrees) or sum(degrees) != len(ids) or
            len(set(ids)) != len(ids) or min(ids) < 0 or max(ids) >= count or
            action["second_weight"] not in ((1, 2, 3) if degrees == [2] else (1,))):
        raise ValueError("bad placement or partition")
    if entry["status"] != "OK":
        if ("cost" in entry or entry["planner_rank"] or
                entry["status"] not in ("MIXED_TP", "CAPACITY", "UNREACHABLE")):
            raise ValueError("bad rejected action or planner admission")
        return
    cost = entry["cost"]
    if any(not math.isfinite(v) or v < 0 for v in cost.values()):
        raise ValueError("invalid cost")
    service = sum(cost[k] for k in ("transfer_ms", "control_ms", "wait_ms",
                                     "prefill_ms", "decode_ms"))
    if (not math.isclose(service + cost["prepare_ms"], cost["first_ms"]) or
            not math.isclose(service + cost["prepare_ms"] / turns, cost["amortized_ms"]) or
            cost["fetch_max_ms"] > cost["prepare_ms"] or not cost["first_ms"]):
        raise ValueError("inconsistent phase accounting")


def _training_mode(action):
    d = action["degrees"]
    if len(d) == 1:
        return "Single" if d == [1] else f"TP-{d[0]}"
    return "Hybrid" if max(d) > 1 else f"PP-{len(d)}"


def _check_training_network(scene):
    """Verify the complete simulated environment independently of its probe budget."""
    net = scene["network"]
    count = scene["provider_count"]
    sites = net["sites"]
    allowed = {0} if scene["topology"] == "star" else {0, 1}
    if (scene["topology"] not in ("star", "shared-bridge", "aggregation") or
            len(sites) != count or set(sites) != allowed or
            net["user_site"] not in allowed or net["repo_site"] not in allowed or
            len(net["branches"]) != count or not set(net["branches"]) <= {0, 1} or
            len(scene["execution_factors"]) != count or
            any(not math.isfinite(net[k]) or net[k] <= 0 for k in
                ("local_ms", "bridge_ms", "bridge_mbps", "repo_mbps", "asymmetry")) or
            not 0 <= net["background"] < 1 or not 0 <= net["loss_percent"] <= 100 or
            not 0 <= net["jitter_ms"] < math.inf or net["slow_side"] not in (0, 1)):
        raise ValueError("invalid simulated network")
    if [p["provider"] for p in scene["resources"]] != [f"/p/{i}" for i in range(count)]:
        raise ValueError("simulated network provider order mismatch")
    edges = {(i, j) for i in range(count) for j in range(count) if i != j}
    for path in scene["paths"]:
        edge = path["src"], path["dst"]
        if (edge not in edges or not path["method"] or
                path["state"] not in ("fresh", "expired", "unstable", "unreachable") or
                not 0 <= path["age_ms"] < path["period_ms"] or
                any(not 0 < path[k] < math.inf for k in ("factor", "rtt_ms", "goodput_mbps"))):
            raise ValueError("invalid simulated path")
        edges.remove(edge)
    if edges:
        raise ValueError("missing simulated path")


def export_training(scenes, outcomes, calibration, directory):
    """Export one observation and many counterfactuals, isolated from hidden conditions."""
    import sqlite3
    from collections import Counter, defaultdict
    from itertools import zip_longest

    def pack(value):
        return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)

    directory.mkdir(parents=True, exist_ok=True)
    db_path = directory / "training.sqlite"
    if db_path.exists():
        raise FileExistsError(db_path)
    db = sqlite3.connect(db_path)
    db.executescript("""
        PRAGMA foreign_keys=ON;
        CREATE TABLE scene(id TEXT PRIMARY KEY, group_id TEXT, split TEXT, stratum TEXT,
                           topology TEXT, trace_job TEXT, hidden_json TEXT, planner_ms REAL,
                           exhausted INT, feature_hash TEXT);
        CREATE TABLE observation(id TEXT PRIMARY KEY REFERENCES scene, model TEXT,
                                 workload_json TEXT, provider_count INT, paths_json TEXT);
        CREATE TABLE provider(id TEXT REFERENCES scene, idx INT, facts_json TEXT,
                              PRIMARY KEY(id,idx));
        CREATE TABLE action(id TEXT REFERENCES scene, idx INT, mode TEXT, layout_json TEXT,
                            PRIMARY KEY(id,idx), UNIQUE(id,layout_json));
        CREATE TABLE outcome(id TEXT, idx INT, source TEXT, status TEXT, planner_rank INT,
                            first_ms REAL, amortized_ms REAL, phases_json TEXT,
                            PRIMARY KEY(id,idx), FOREIGN KEY(id,idx) REFERENCES action);
        CREATE TABLE provenance(name TEXT PRIMARY KEY, value TEXT);
        CREATE VIEW simulation AS
            SELECT s.split, s.group_id, a.id, a.idx, a.mode, a.layout_json, o.status,
                   o.first_ms, o.amortized_ms FROM action a JOIN scene s USING(id)
                   JOIN outcome o USING(id,idx) WHERE o.source='SIM';
    """)
    splits, groups, jobs, features = Counter(), defaultdict(list), {}, {}
    modes, statuses, topologies, strata, count_by_n = (Counter() for _ in range(5))
    coverage = defaultdict(Counter)
    selected, winners = Counter(), Counter()
    planning, ranks = [], []
    for name, path in (("calibration", calibration), ("scenes", scenes), ("outcomes", outcomes)):
        db.execute("INSERT INTO provenance VALUES (?,?)",
                   (name + "_sha256", hashlib.sha256(path.read_bytes()).hexdigest()))
    db.execute("INSERT INTO provenance VALUES (?,?)", ("calibration", calibration.read_text()))
    with scenes.open() as raw, outcomes.open() as labels, db:
        for row, sample in zip_longest(raw, labels):
            if not row or not sample:
                raise ValueError("scene/label count mismatch")
            s, t = json.loads(row), json.loads(sample)
            key, split, group = s["scenario_id"], s["split"], s["group"]
            n, peers, w = s["provider_count"], s["resources"], s["workload"]
            if (s["schema"] != "ndnsf-spec295-training-v3" or t["scenario_id"] != key or
                    t["source"] != "SIM" or n != len(peers) or not 1 <= n <= 10):
                raise ValueError("scene/label mismatch")
            _check_training_network(s)
            job = (s["network"]["trace"] or {}).get("job")
            if job and jobs.setdefault(job, split) != split:
                raise ValueError("trace leakage")
            groups[group].append(s)
            strata[s["suite"]] += 1
            count_by_n[n] += 1
            topologies[s["topology"]] += 1
            splits[split] += 1
            planning.append(t["planning_ms"])
            paths = t["observations"]
            edges = {(p["src"], p["dst"]) for p in paths}
            if len(edges) != len(paths) or len(edges) > 8 or any(
                    not (0 <= i < n and 0 <= j < n and i != j) for i, j in edges):
                raise ValueError("probe budget or endpoint mismatch")
            fresh = 0
            for path in paths:
                if path["state"] == "fresh":
                    if (path["age_ms"] > 4000 or path["goodput_mbps"] <= 0 or
                            path["rtt_ms"] <= 0):
                        raise ValueError("invalid measurement")
                    fresh += 1
                elif "goodput_mbps" in path or "rtt_ms" in path:
                    raise ValueError("unknown rate leaked")
            # Keep only data available before assignment. The full graph and time noise
            # are in scene.hidden_json. Do not join them into training features.
            facts = [{k: p[k] for k in (
                "backend", "cpu_threads", "cpu_millicores", "cpu_throttled_ratio",
                "host_memory_gib", "device_memory_gib", "total_device_memory_gib",
                "staging_gib", "nic_mbps", "disk_mib_s", "queue_depth", "worker_count",
                "estimated_wait_ms", "compute_time_factor", "material", "cache_pct",
                "resident_range", "repo_goodput_mbps", "repo_rtt_ms", "user_rtt_ms")}
                     for p in peers]
            fingerprint = hashlib.sha256(pack([w, facts, paths]).encode()).hexdigest()
            if features.setdefault(fingerprint, group) != group:
                raise ValueError("duplicate decision input in unrelated groups")
            db.execute("INSERT INTO scene VALUES (?,?,?,?,?,?,?,?,?,?)",
                       (key, group, split, s["suite"], s["topology"], job, pack(s),
                        t["planning_ms"], t["budget_exhausted"], fingerprint))
            db.execute("INSERT INTO observation VALUES (?,?,?,?,?)",
                       (key, "Qwen3.6-27B-INT4", pack(w), n, pack(paths)))
            db.executemany("INSERT INTO provider VALUES (?,?,?)",
                           ((key, i, pack(p)) for i, p in enumerate(facts)))
            eligible, rank_one = [], []
            if n < 3 and len(t["actions"]) != (1 if n == 1 else 134):
                raise ValueError("incomplete small action domain")
            for idx, entry in enumerate(t["actions"]):
                _check_training_action(entry, n, w["expected_turns"])
                action, status = entry["action"], entry["status"]
                mode = _training_mode(action)
                statuses[status] += 1
                cost = entry.get("cost", {})
                db.execute("INSERT INTO action VALUES (?,?,?,?)", (key, idx, mode, pack(action)))
                db.execute("INSERT INTO outcome VALUES (?,?,?,?,?,?,?,?)", (
                    key, idx, t["source"], status, entry["planner_rank"], cost.get("first_ms"),
                    cost.get("amortized_ms"), pack(cost) if cost else None))
                if status == "OK":
                    eligible.append((cost["amortized_ms"], mode))
                    modes[mode] += 1
                    if entry["planner_rank"] == 1:
                        rank_one.append((cost["amortized_ms"], mode))
            c = coverage[f"{split}/{n}"]
            c["scenes"] += 1
            c["partial"] += fresh < n * (n - 1)
            c["multi_action"] += len(eligible) >= 2
            c["no_valid_sample"] += not eligible
            c["exhausted"] += t["budget_exhausted"]
            if eligible:
                best, winner = min(eligible)
                winners[winner] += 1
                if not rank_one:
                    c["missed"] += 1
                elif len(rank_one) != 1:
                    raise ValueError("duplicate planner selection")
                else:
                    score, chosen = rank_one[0]
                    selected[chosen] += 1
                    if split == "test":
                        ranks.append(100 * (score / best - 1))
        for pair in groups.values():
            if len(pair) != (2 if pair[0]["suite"] == "pair" else 1) or len(
                    {(s["split"], s["seed"], s["axis"]) for s in pair}) != 1:
                raise ValueError("broken pair or group leakage")
    if db.execute("PRAGMA integrity_check").fetchone()[0] != "ok":
        raise ValueError("sqlite integrity check failed")
    db.close()
    return dict(source="SIM", scenes=sum(splits.values()), distinct_inputs=len(features),
                groups=len(groups), trace_jobs=jobs, by_split=splits, strata=strata,
                topologies=topologies, counts=count_by_n, coverage=dict(coverage),
                outcomes=statuses, feasible_actions=modes, sampled_winners=winners,
                planner_selected=selected, planning_p95_ms=sorted(planning)[math.ceil(.95*len(planning))-1],
                test_matched=len(ranks), test_median_regret_pct=statistics.median(ranks) if ranks else None,
                test_p95_regret_pct=sorted(ranks)[math.ceil(.95*len(ranks))-1] if ranks else None)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Analyze Spec 295 Tier A/Tier B results: per-strategy metrics, "
            "oracle-best regret, P50/P95/P99, S8 held-out generalization, S9 "
            "ablation table and phase-boundary CSV."
        )
    )
    parser.add_argument("--dataset-dir", type=Path, default=DATASET_DIR,
                        help=f"fixture dataset dir (default {DATASET_DIR})")
    parser.add_argument("--hetero-dataset", type=Path)
    parser.add_argument("--calibration", type=Path)
    parser.add_argument("--qwen27b", action="store_true",
                        help="read the capacity study files from --dataset-dir")
    parser.add_argument("--tier-a-results", type=Path, default=None,
                        help="Tier A results JSONL (or directory); default <dataset-dir>/tier-a-results.jsonl")
    parser.add_argument("--tier-b-results", type=Path, default=None,
                        help="Tier B results root (<suite>/<run_id>/attempt-N/result.json)")
    parser.add_argument("--output-dir", type=Path, default=DEFAULT_OUTPUT_DIR,
                        help=f"analysis output directory (default {DEFAULT_OUTPUT_DIR})")
    parser.add_argument("--training-scenes", type=Path, help="v3 counterfactual input JSONL")
    parser.add_argument("--self-test", action="store_true",
                        help="synthesize fixtures in a temp dir and verify metrics")
    return parser


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.self_test:
        return _self_test()
    if args.training_scenes:
        if not args.tier_a_results or not args.calibration:
            parser.error("--training-scenes needs --tier-a-results and --calibration")
        summary = export_training(args.training_scenes, args.tier_a_results,
                                  args.calibration, args.output_dir)
        (args.output_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
        return 0
    if args.hetero_dataset:
        if not args.tier_a_results or not args.calibration:
            parser.error("--hetero-dataset requires --calibration and --tier-a-results")
        summary = analyze_hetero(args.hetero_dataset, args.tier_a_results, args.calibration)
        args.output_dir.mkdir(parents=True, exist_ok=True)
        (args.output_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
        return 0
    tier_a_results = args.tier_a_results
    if tier_a_results is None:
        tier_a_results = args.dataset_dir / ("main.jsonl" if args.qwen27b else "tier-a-results.jsonl")
    dataset = "capacity.jsonl" if args.qwen27b else "tier-a-2000.jsonl"
    manifest = "capacity-minindn.json" if args.qwen27b else "tier-b-minindn-manifest.json"
    try:
        summary = analyze(
            tier_a_dataset=args.dataset_dir / dataset,
            manifest_path=args.dataset_dir / manifest,
            tier_a_results=tier_a_results,
            tier_b_results=args.tier_b_results,
            output_dir=args.output_dir,
            model="Qwen3.6-27B-INT4" if args.qwen27b else "Qwen3-0.6B",
        )
    except (OSError, ValueError, json.JSONDecodeError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1
    print(
        f"analysis written to {args.output_dir}: "
        f"tierA rows={summary['tier_a']['rows']} scenarios={summary['tier_a']['scenarios_with_costs']} | "
        f"tierB rows={summary['tier_b']['rows']} scenarios={summary['tier_b']['scenarios_with_costs']} | "
        f"heldout={len(summary['tier_b']['heldout']['executed_heldout_scenarios'])} | "
        f"ablations={sum(1 for row in summary['tier_b']['s9_ablations'] if row['runs'])} | "
        f"boundary_rows={len(summary['phase_boundary'])}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
