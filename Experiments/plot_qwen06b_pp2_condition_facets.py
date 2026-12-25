#!/usr/bin/env python3
"""Split the warm-cache network sensitivity into three facet figures.

Each figure varies one network factor while the other two stay at the baseline
(1 Gbps / 1 ms / 0%): bandwidth, link delay and packet loss. Values come from
the retained evidence CSVs, so the figures can be regenerated without the
original run root: validated pilot cells use the 10-repeat mean and stdev,
baseline cells with T2 repeats use the T2 mean and stdev, and all other cells
use the single T1 warm observation.
"""

from __future__ import annotations

import argparse
import csv
import statistics
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

BASELINE = (1000, "1ms", "0")

# (figure suffix, title factor, fixed description, varied values)
FACETS = [
    ("bandwidth", "bandwidth", "delay=1 ms, loss=0%",
     [1000, 10], lambda bw: (bw, "1ms", "0")),
    ("delay", "link delay", "bandwidth=1000 Mbps, loss=0%",
     ["1ms", "10ms", "30ms"], lambda delay: (1000, delay, "0")),
    ("loss", "packet loss", "bandwidth=1000 Mbps, delay=1 ms",
     ["0", "0.01", "1"], lambda loss: (1000, "1ms", loss)),
]


def key_of(row: dict) -> tuple:
    return (int(row["k"]), int(row["bandwidth_mbps"]),
            row["delay"], row["loss_percent"])


def load_warm(path: Path) -> dict[tuple, dict]:
    cells = {}
    with path.open(newline="") as handle:
        for row in csv.DictReader(handle):
            cells[key_of(row)] = row
    return cells


def load_validated(path: Path) -> dict[tuple, tuple[float, float]]:
    validated = {}
    with path.open(newline="") as handle:
        for row in csv.DictReader(handle):
            if int(row["complete"]) == 0 or not row["mean_ms"]:
                continue
            key = (int(row["k"]), int(row["bandwidth_mbps"]),
                   row["delay"], row["loss_percent"])
            validated[key] = (float(row["mean_ms"]),
                              float(row["stdev_ms"] or 0.0))
    return validated


def load_exchange_means(path: Path) -> tuple[float, float]:
    rows = []
    with path.open(newline="") as handle:
        for row in csv.DictReader(handle):
            rows.append((int(row["tensor_bytes"]), int(row["wire_bytes"])))
    if not rows:
        return 0.0, 0.0
    tensor = statistics.mean(item[0] for item in rows) / 1048576
    wire = statistics.mean(item[1] for item in rows) / 1048576
    return tensor, wire


def cell_value(key: tuple, cells: dict, validated: dict) -> tuple[float, float]:
    """Return (mean_ms, stdev_ms) or (nan, 0) for a missing/failed cell."""
    row = cells.get(key)
    if row is None or row["t1_failed"] == "True":
        return float("nan"), 0.0
    if key in validated:
        return validated[key]
    if key[1:] == BASELINE[1:]:
        if int(row["t2_n"] or 0) > 0 and row["t2_warm_mean_ms"]:
            stdev = float(row["t2_warm_stdev_ms"] or 0.0) if row["t2_warm_stdev_ms"] else 0.0
            return float(row["t2_warm_mean_ms"]), stdev
    return float(row["t1_warm_ms"]), 0.0


def value_label(suffix: str, value) -> str:
    if suffix == "bandwidth":
        return f"{value} Mbps"
    if suffix == "delay":
        return f"{value}"
    return f"{value}% loss"


def plot_facet(suffix: str, factor: str, fixed: str, values: list, make_key,
               cells: dict, validated: dict, exchange: tuple[float, float],
               colors: list[str], output: Path) -> None:
    fig, ax = plt.subplots(figsize=(13.5, 6.5))
    facet_failed = 0
    for index, value in enumerate(values):
        state = make_key(value)
        baseline = state == BASELINE
        ys = []
        failed_ks = []
        for k in range(1, 28):
            mean_ms, _ = cell_value((k, state[0], state[1], state[2]),
                                    cells, validated)
            if mean_ms != mean_ms:
                ys.append(float("nan"))
                failed_ks.append(k)
                continue
            ys.append(mean_ms / 1000.0)
        ax.plot(
            list(range(1, 28)), ys, marker="o", markersize=3,
            color="#111111" if baseline else colors[index],
            linestyle="-" if baseline else "--",
            linewidth=2.6 if baseline else 1.4,
            label=("baseline " if baseline else "") + value_label(suffix, value),
        )
        for k in failed_ks:
            facet_failed += 1
            ax.plot(k, 0.02, marker="x", linestyle="none", color="#c44e52",
                    transform=ax.get_xaxis_transform(), clip_on=False)
    ax.set_xlim(0.5, 27.5)
    ax.set_xticks([1, 7, 14, 21, 27])
    ax.set_xlabel("partition k (Stage 0 layers; Stage 1 = 28-k)")
    ax.set_ylabel("warm e2e (s)")
    ax.grid(alpha=0.25)
    ax.legend(fontsize=9.5, loc="center left", bbox_to_anchor=(1.01, 0.5),
              frameon=True)
    fig.suptitle(
        f"Warm-cache network sensitivity (provisional): {factor} facet"
        f"  (fixed: {fixed})\n"
        "black bold = baseline 1 Gbps/1 ms/0%; dashed curves = varied levels\n"
        f"red x = failed/missing (n={facet_failed}); "
        f"exchange per 2-turn trial: {exchange[0]:.3f} MiB activation tensor "
        f"payload / {exchange[1]:.3f} MiB NDN wire bytes",
        fontsize=11.5, linespacing=1.35,
    )
    fig.tight_layout(rect=(0, 0, 0.86, 0.86))
    output.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(output, dpi=180)
    fig.savefig(output.with_suffix(".svg"))
    plt.close(fig)
    print(f"wrote {output} and {output.with_suffix('.svg')}")


def main() -> int:
    parser = argparse.ArgumentParser()
    evidence = Path("specs/290-qwen-pp2-layer-split/evidence")
    parser.add_argument("--warm-csv", type=Path,
                        default=evidence / "qwen06b-pp2-warm-e2e.csv")
    parser.add_argument("--repeat-csv", type=Path,
                        default=evidence / "qwen06b-pp2-repeat-pilot-10.csv")
    parser.add_argument("--exchange-csv", type=Path,
                        default=evidence / "qwen06b-pp2-exchange-volume.csv")
    parser.add_argument("--output-dir", type=Path, default=evidence)
    args = parser.parse_args()

    cells = load_warm(args.warm_csv)
    if len(cells) != 486:
        raise SystemExit(f"expected 486 T1 cells, found {len(cells)}")
    validated = load_validated(args.repeat_csv)
    exchange = load_exchange_means(args.exchange_csv)

    palette = ["#ff7f0e", "#2ca02c", "#17becf", "#9467bd", "#d62728"]
    for suffix, factor, fixed, values, make_key in FACETS:
        plot_facet(
            suffix, factor, fixed, values, make_key, cells, validated, exchange,
            palette,
            args.output_dir / f"qwen06b-pp2-warm-e2e-{suffix}.png",
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
