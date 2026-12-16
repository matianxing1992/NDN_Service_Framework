#!/usr/bin/env python3
"""Summarize the 10-repeat Spec 290 stability pilot.

The pilot covers baseline 1 Gbps/1 ms/0% at k=1,14,27 and three representative
1% loss cells.  Each cell was run sequentially with a fresh deployment.  This
script keeps failed attempts visible, reports mean/median/dispersion, and writes
a small raw-repeat figure plus a CSV/JSON summary.
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import statistics
from collections import defaultdict
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

T_CRITICAL_95 = {2: 12.706, 3: 4.303, 4: 3.182, 5: 2.776, 6: 2.571,
                 7: 2.447, 8: 2.365, 9: 2.306, 10: 2.262}

# Each representative cell keeps its five earlier complete repetitions and
# adds five repetitions from validate-10, for ten serial observations total.
PILOT_SOURCE_PHASES = {
    (1, 1000, "1ms", "0"): ("validate-seq", "validate-10"),
    (14, 1000, "1ms", "0"): ("validate-seq", "validate-10"),
    (27, 1000, "1ms", "0"): ("validate-seq", "validate-10"),
    (4, 1000, "1ms", "1"): ("validate-source", "validate-10"),
    (14, 1000, "1ms", "1"): ("validate-fixed", "validate-10"),
    (1, 10, "30ms", "1"): ("validate-final-k1", "validate-10"),
}


def warm_ms(result: dict) -> float | None:
    for turn in result.get("turns", []):
        if turn.get("turn") == 1 and turn.get("wall_ms") is not None:
            return float(turn["wall_ms"])
    return None


def load_attempts(root: Path):
    attempts = defaultdict(list)
    for cell_key, phases in PILOT_SOURCE_PHASES.items():
        ordinal = 1
        for phase in phases:
            for path in sorted((root / phase).glob("*/attempt-*/result.json")):
                try:
                    raw = json.loads(path.read_text())
                except Exception:
                    continue
                key = (int(raw["k"]), int(raw["bandwidth_mbps"]),
                       str(raw["delay"]), str(raw["loss_percent"]))
                if key != cell_key:
                    continue
                attempts[key].append((ordinal, raw.get("status"), warm_ms(raw), raw.get("failure")))
                ordinal += 1
    for rows in attempts.values():
        rows.sort(key=lambda item: item[0])
    return attempts


def summarize(key, rows):
    complete = [row for row in rows if row[1] == "COMPLETE" and row[2] is not None]
    values = sorted(row[2] for row in complete)
    n = len(values)
    mean = statistics.mean(values) if values else None
    median = statistics.median(values) if values else None
    stdev = statistics.stdev(values) if n > 1 else 0.0
    q1 = q3 = None
    if n > 1:
        sorted_values = sorted(values)
        def quantile(fraction):
            pos = fraction * (n - 1)
            lo = int(math.floor(pos))
            hi = int(math.ceil(pos))
            if lo == hi:
                return sorted_values[lo]
            return sorted_values[lo] + (sorted_values[hi] - sorted_values[lo]) * (pos - lo)
        q1, q3 = quantile(0.25), quantile(0.75)
    critical = T_CRITICAL_95.get(n)
    ci95_half = critical * stdev / math.sqrt(n) if critical and n > 1 else None
    return {
        "cell": key,
        "attempts": len(rows),
        "complete": n,
        "failed": len(rows) - n,
        "failure_rate": (len(rows) - n) / len(rows) if rows else None,
        "warm_ms": values,
        "mean_ms": mean,
        "median_ms": median,
        "stdev_ms": stdev,
        "q1_ms": q1,
        "q3_ms": q3,
        "iqr_ms": (q3 - q1) if q1 is not None else None,
        "min_ms": min(values) if values else None,
        "max_ms": max(values) if values else None,
        "ci95_half_width_ms": ci95_half,
        "attempts_detail": [
            {"attempt": row[0], "status": row[1], "warm_ms": row[2], "failure": row[3]}
            for row in rows
        ],
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--results-root", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/matrix-results"))
    parser.add_argument("--output", type=Path,
                        default=Path("specs/290-qwen-pp2-layer-split/evidence/qwen06b-pp2-repeat-pilot-10.png"))
    parser.add_argument("--csv", type=Path,
                        default=Path("specs/290-qwen-pp2-layer-split/evidence/qwen06b-pp2-repeat-pilot-10.csv"))
    parser.add_argument("--json", type=Path,
                        default=Path("specs/290-qwen-pp2-layer-split/evidence/qwen06b-pp2-repeat-pilot-10.json"))
    args = parser.parse_args()

    attempts = load_attempts(args.results_root)
    if not attempts:
        raise SystemExit("no repeat-pilot results")
    stats = [summarize(key, rows) for key, rows in sorted(attempts.items())]
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.csv.parent.mkdir(parents=True, exist_ok=True)
    args.json.parent.mkdir(parents=True, exist_ok=True)

    fieldnames = ["k", "bandwidth_mbps", "delay", "loss_percent", "attempts",
                  "complete", "failed", "failure_rate", "warm_ms", "mean_ms",
                  "median_ms", "stdev_ms", "q1_ms", "q3_ms", "iqr_ms",
                  "min_ms", "max_ms", "ci95_half_width_ms"]
    with args.csv.open("w", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=fieldnames)
        writer.writeheader()
        for item in stats:
            key = item["cell"]
            row = {
                "k": key[0], "bandwidth_mbps": key[1], "delay": key[2],
                "loss_percent": key[3],
                **{name: item[name] for name in fieldnames if name not in
                   ("k", "bandwidth_mbps", "delay", "loss_percent")},
            }
            row["warm_ms"] = ";".join(f"{value:.3f}" for value in item["warm_ms"])
            writer.writerow(row)
    args.json.write_text(json.dumps({
        "schema": "ndnsf-spec290-repeat-pilot-v1",
        "protocol": "sequential, fresh deployment per attempt, 10 observations per representative cell, ack_timeout_ms=5000, warm per-k provider cache",
        "cells": stats,
    }, indent=2) + "\n")

    count = len(stats)
    columns = 2
    rows = math.ceil(count / columns)
    fig, axes = plt.subplots(rows, columns, figsize=(14, 4.5 * rows), squeeze=False)
    for index, item in enumerate(stats):
        ax = axes[index // columns][index % columns]
        key = item["cell"]
        attempts_detail = item["attempts_detail"]
        xs = [row["attempt"] for row in attempts_detail]
        ys = [row["warm_ms"] / 1000.0
              if row["status"] == "COMPLETE" and row["warm_ms"] is not None
              else float("nan")
              for row in attempts_detail]
        ax.plot(xs, ys, marker="o", linestyle="none", markersize=6,
                color="#1f5a99", label="attempt")
        for row in attempts_detail:
            if row["status"] != "COMPLETE" or row["warm_ms"] is None:
                ax.plot(row["attempt"], 0.02, marker="x", linestyle="none",
                        color="#c44e52", transform=ax.get_xaxis_transform(), clip_on=False)
        if item["mean_ms"] is not None:
            ax.axhline(item["mean_ms"] / 1000.0, color="#333333", linewidth=1.2,
                       label=f"mean {item['mean_ms'] / 1000.0:.3f} s")
        if item["median_ms"] is not None:
            ax.axhline(item["median_ms"] / 1000.0, color="#dd8452", linewidth=1.2,
                       linestyle="--", label=f"median {item['median_ms'] / 1000.0:.3f} s")
        if item["mean_ms"] is not None:
            ax.axhspan((item["mean_ms"] - item["stdev_ms"]) / 1000.0,
                       (item["mean_ms"] + item["stdev_ms"]) / 1000.0,
                       color="#1f5a99", alpha=0.12, label="mean ± 1 sd")
        title = f"k={key[0]}, {key[1]}M/{key[2]}/{key[3]}%  (complete {item['complete']}/{item['attempts']})"
        ax.set_title(title, fontsize=9)
        ax.set_xlabel("sequential attempt")
        ax.set_ylabel("warm e2e (s)")
        ax.set_xlim(0.5, max(xs) + 0.5)
        ax.grid(alpha=0.25)
        ax.legend(fontsize=7, loc="best")
    for index in range(count, rows * columns):
        axes[index // columns][index % columns].axis("off")
    fig.suptitle("Spec 290 10-repeat sequential stability pilot (provisional)", fontsize=11)
    fig.tight_layout(rect=(0, 0, 1, 0.95))
    fig.savefig(args.output, dpi=180)
    fig.savefig(args.output.with_suffix(".svg"))
    print(f"wrote {args.output}, {args.csv}, {args.json}")
    for item in stats:
        key = item["cell"]
        print(key, "complete", item["complete"], "/", item["attempts"],
              "mean", item["mean_ms"], "median", item["median_ms"],
              "sd", item["stdev_ms"], "ci95±", item["ci95_half_width_ms"])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
