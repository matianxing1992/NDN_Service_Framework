#!/usr/bin/env python3
"""Plot the Qwen3-0.6B INT4 PP-2 MiniNDN results.

The primary output is one multi-panel figure covering all 18 star network
states. Each panel plots the warm-turn end-to-end latency against split k and
shows T2 repeat dispersion where a cell was repeated. The script also writes a
compact CSV so the plotted values can be checked without reading the figure.
"""

from __future__ import annotations

import argparse
import csv
import json
import statistics
from collections import defaultdict
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

STATES = [
    (bw, delay, loss)
    for bw in (1000, 10)
    for delay in ("1ms", "10ms", "30ms")
    for loss in ("0", "0.01", "1")
]


def warm_ms(result: dict) -> float | None:
    for turn in result.get("turns", []):
        if turn.get("turn") == 1 and turn.get("wall_ms") is not None:
            return float(turn["wall_ms"])
    return None


def cold_ms(result: dict) -> float | None:
    for turn in result.get("turns", []):
        if turn.get("turn") == 0 and turn.get("wall_ms") is not None:
            return float(turn["wall_ms"])
    return None


def read_result(path: Path) -> dict | None:
    try:
        result = json.loads(path.read_text())
    except Exception:
        return None
    if result.get("status") != "COMPLETE":
        return None
    if warm_ms(result) is None:
        return None
    return result


def load(root: Path):
    t1 = {}
    failed = {}
    for path in sorted((root / "t1").glob("*/result.json")):
        try:
            raw = json.loads(path.read_text())
        except Exception:
            continue
        key = (int(raw["k"]), int(raw["bandwidth_mbps"]),
               str(raw["delay"]), str(raw["loss_percent"]))
        result = read_result(path)
        if result is None:
            failed.setdefault(key[1:], []).append(key[0])
            continue
        t1[key] = result
    # Successful repair runs replace the original diagnostic failure in the
    # plotting view while preserving the original t1 result files.
    for path in sorted((root / "t1-repair").glob("*/result.json")):
        result = read_result(path)
        if result is None:
            continue
        key = (int(result["k"]), int(result["bandwidth_mbps"]),
               str(result["delay"]), str(result["loss_percent"]))
        t1[key] = result
        failed[key[1:]] = [k for k in failed.get(key[1:], []) if k != key[0]]
    t2 = defaultdict(list)
    for path in sorted(root.glob("t2-r*/*/result.json")):
        result = read_result(path)
        if result is None:
            continue
        key = (int(result["k"]), int(result["bandwidth_mbps"]),
               str(result["delay"]), str(result["loss_percent"]))
        t2[key].append(result)
    return t1, t2, failed


PILOT_SOURCE_PHASES = {
    (1, 1000, "1ms", "0"): ("validate-seq", "validate-10"),
    (14, 1000, "1ms", "0"): ("validate-seq", "validate-10"),
    (27, 1000, "1ms", "0"): ("validate-seq", "validate-10"),
    (4, 1000, "1ms", "1"): ("validate-source", "validate-10"),
    (14, 1000, "1ms", "1"): ("validate-fixed", "validate-10"),
    (1, 10, "30ms", "1"): ("validate-final-k1", "validate-10"),
}


def load_validation(root: Path):
    values = defaultdict(list)
    for cell_key, phases in PILOT_SOURCE_PHASES.items():
        for phase in phases:
            for path in sorted((root / phase).glob("*/attempt-*/result.json")):
                result = read_result(path)
                if result is None:
                    continue
                key = (int(result["k"]), int(result["bandwidth_mbps"]),
                       str(result["delay"]), str(result["loss_percent"]))
                if key != cell_key:
                    continue
                value = warm_ms(result)
                if value is not None:
                    values[key].append(value)
    return values


def exchange_volume(result: dict) -> dict:
    """Return sent tensor payload and NDN wire bytes for one result cell.

    Each request record is one provider/turn pair.  Sender-side transfer
    records are counted once, so receiver duplicates are not double-counted.
    Control bytes are the final cumulative provider runtime counter per record.
    """
    tensor = wire = control = 0
    requests = sends = 0
    for records in result.get("provider_statistics", {}).values():
        for record in records:
            if record.get("type") != "request":
                continue
            requests += 1
            for transfer in record.get("workStatistics", {}).get("transfers", []):
                if transfer.get("direction") != "send":
                    continue
                sends += 1
                tensor += int(transfer.get("tensorBytes") or 0)
                wire += int(transfer.get("wireBytes") or 0)
            metrics = record.get("runtimeMetrics") or []
            if metrics:
                control += int(metrics[-1].get("controlBytes") or 0)
    return {
        "tensor_bytes": tensor,
        "wire_bytes": wire,
        "control_bytes": control,
        "request_records": requests,
        "send_transfers": sends,
    }


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--results-root", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/matrix-results"))
    parser.add_argument("--output", type=Path,
                        default=Path("specs/290-qwen-pp2-layer-split/evidence/qwen06b-pp2-warm-e2e.png"))
    parser.add_argument("--csv", type=Path,
                        default=Path("specs/290-qwen-pp2-layer-split/evidence/qwen06b-pp2-warm-e2e.csv"))
    args = parser.parse_args()
    t1, t2, failed = load(args.results_root)
    validation = load_validation(args.results_root)
    if not t1:
        raise SystemExit("no complete T1 results")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.csv.parent.mkdir(parents=True, exist_ok=True)

    volume_rows = []
    for (k, bw, delay, loss), result in sorted(t1.items()):
        volume = exchange_volume(result)
        if volume["request_records"] == 0:
            continue
        volume_rows.append({
            "k": k, "bandwidth_mbps": bw, "delay": delay, "loss_percent": loss,
            **volume,
        })
    volume_by_k = defaultdict(list)
    for item in volume_rows:
        volume_by_k[item["k"]].append(item)
    tensor_mean = statistics.mean(item["tensor_bytes"] for item in volume_rows)
    wire_mean = statistics.mean(item["wire_bytes"] for item in volume_rows)
    control_mean = statistics.mean(item["control_bytes"] for item in volume_rows)

    rows = []
    for (k, bw, delay, loss), result in sorted(t1.items()):
        values = [warm_ms(item) for item in t2.get((k, bw, delay, loss), [])]
        values = [value for value in values if value is not None]
        rows.append({
            "k": k, "bandwidth_mbps": bw, "delay": delay, "loss_percent": loss,
            "t1_warm_ms": warm_ms(result), "t1_cold_ms": cold_ms(result),
            "t2_n": len(values),
            "t2_warm_mean_ms": statistics.mean(values) if values else "",
            "t2_warm_stdev_ms": statistics.stdev(values) if len(values) > 1 else "",
            "t1_failed": k in failed.get((bw, delay, loss), []),
        })
    with args.csv.open("w", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)

    fig, axes = plt.subplots(3, 6, figsize=(22, 11), sharex=True, sharey=False)
    columns = [(bw, loss) for bw in (1000, 10) for loss in ("0", "0.01", "1")]
    for row_index, delay in enumerate(("1ms", "10ms", "30ms")):
        for col_index, (bw, loss) in enumerate(columns):
            ax = axes[row_index][col_index]
            points = sorted(
                ((k, result) for (k, b, d, l), result in t1.items()
                 if b == bw and d == delay and l == loss),
                key=lambda item: item[0],
            )
            xs = [item[0] for item in points]
            ys = []
            errs = []
            baseline_state = (bw, delay, loss) == (1000, "1ms", "0")
            for k, result in points:
                repeats = [warm_ms(item) for item in t2.get((k, bw, delay, loss), [])
                           if warm_ms(item) is not None]
                if baseline_state and repeats:
                    ys.append(statistics.mean(repeats) / 1000.0)
                else:
                    ys.append(warm_ms(result) / 1000.0)
                errs.append(statistics.stdev(repeats) / 1000.0 if len(repeats) > 1 else 0.0)
            ax.errorbar(xs, ys, yerr=errs, fmt="o-", markersize=3, linewidth=1.0,
                        capsize=2, color="#1f5a99")
            for k in failed.get((bw, delay, loss), []):
                ax.plot(k, 0.02, marker="x", linestyle="none", color="#c44e52",
                        transform=ax.get_xaxis_transform(), clip_on=False)
            if ys:
                best = points[min(range(len(points)), key=lambda index: ys[index])][0]
                ax.axvline(best, color="#c44e52", linestyle=":", linewidth=1.0)
                fail_text = f" fail n={len(failed.get((bw, delay, loss), []))}" if failed.get((bw, delay, loss)) else ""
                ax.text(0.98, 0.90, f"best k={best}{fail_text}", transform=ax.transAxes,
                        ha="right", va="top", fontsize=8)
            ax.set_title(f"bw={bw} Mbps  delay={delay}  loss={loss}%", fontsize=8)
            ax.set_xlim(0.5, 27.5)
            ax.set_xticks([1, 7, 14, 21, 27])
            ax.tick_params(labelsize=7)
            if row_index == 2:
                ax.set_xlabel("k (stage 0 layers; stage 1 = 28-k)", fontsize=8)
            if col_index == 0:
                ax.set_ylabel("warm e2e (s)", fontsize=8)
    fig.suptitle("Qwen3-0.6B INT4 PP-2 MiniNDN: warm-cache network sensitivity (provisional)\n"
                 "(points: T1 warm; baseline panel: T2 mean; error bars: T2 repeats; red x: T1 named failure)",
                 fontsize=13)
    fig.tight_layout(rect=(0, 0, 1, 0.96))
    fig.savefig(args.output, dpi=180)
    print(f"wrote {args.output} and {args.csv} from {len(t1)} T1 cells")

    # Keep the 27-cell cold-start baseline separate from the warm-cache
    # network-sensitivity matrix.
    baseline_items = sorted(
        ((k, result) for (k, b, d, l), result in t1.items()
         if (b, d, l) == (1000, "1ms", "0")),
        key=lambda item: item[0])
    if baseline_items:
        cold_fig, cold_axes = plt.subplots(1, 2, figsize=(12, 4.5), sharex=True)
        ks = [item[0] for item in baseline_items]
        cold_values = [cold_ms(item[1]) / 1000.0 for item in baseline_items]
        warm_values = []
        warm_errs = []
        for k, result in baseline_items:
            repeats = [warm_ms(item) for item in t2.get((k, 1000, "1ms", "0"), [])
                       if warm_ms(item) is not None]
            warm_values.append((statistics.mean(repeats) if repeats else warm_ms(result)) / 1000.0)
            warm_errs.append(statistics.stdev(repeats) / 1000.0 if len(repeats) > 1 else 0.0)
        cold_axes[0].plot(ks, cold_values, marker="o", markersize=3, color="#7f5a99")
        cold_axes[0].set_title("T1 cold turn (empty provider cache)")
        cold_axes[0].set_xlabel("k (stage 0 layers; stage 1 = 28-k)")
        cold_axes[0].set_ylabel("e2e_cold (s)")
        cold_axes[1].errorbar(ks, warm_values, yerr=warm_errs, marker="o", markersize=3,
                              capsize=2, color="#1f5a99")
        cold_axes[1].set_title("T1/T2 warm turn (warm-cache repeats)")
        cold_axes[1].set_xlabel("k (stage 0 layers; stage 1 = 28-k)")
        cold_axes[1].set_ylabel("e2e_warm (s)")
        for ax in cold_axes:
            ax.set_xlim(0.5, 27.5)
            ax.set_xticks([1, 7, 14, 21, 27])
            ax.grid(alpha=0.25)
        cold_fig.suptitle("Qwen3-0.6B INT4 PP-2 MiniNDN: cold-start baseline (1 Gbps, 1 ms, 0% loss); separate from warm-cache matrix",
                          fontsize=12)
        cold_fig.tight_layout(rect=(0, 0, 1, 0.94))
        cold_png = args.output.parent / "qwen06b-pp2-cold-baseline.png"
        cold_csv = args.csv.parent / "qwen06b-pp2-cold-baseline.csv"
        cold_fig.savefig(cold_png, dpi=180)
        cold_csv.write_text("k,t1_cold_ms,t1_warm_ms,t2_warm_mean_ms,t2_warm_stdev_ms\n" +
                            "".join(
                                f"{k},{cold_ms(result)},{warm_ms(result)},"
                                f"{statistics.mean([warm_ms(item) for item in t2.get((k,1000,'1ms','0'), []) if warm_ms(item) is not None]) if t2.get((k,1000,'1ms','0')) else ''},"
                                f"{statistics.stdev([warm_ms(item) for item in t2.get((k,1000,'1ms','0'), []) if warm_ms(item) is not None]) if len([warm_ms(item) for item in t2.get((k,1000,'1ms','0'), []) if warm_ms(item) is not None]) > 1 else ''}\n"
                                for k, result in baseline_items))
        print(f"wrote {cold_png} and {cold_csv}")

    # 6-panel network-facet view: x=k, y=e2e, loss lines per bandwidth/delay panel.
    # The top-left 1 Gbps / 1 ms / 0% line is the highlighted baseline.
    grid_fig, grid_axes = plt.subplots(3, 2, figsize=(15, 12), sharex=True)
    loss_colors = {"0": "#1f5a99", "0.01": "#dd8452", "1": "#c44e52"}
    loss_labels = {"0": "0% loss", "0.01": "0.01% loss", "1": "1% loss"}
    for row_index, delay in enumerate(("1ms", "10ms", "30ms")):
        for col_index, bw in enumerate((1000, 10)):
            ax = grid_axes[row_index][col_index]
            for loss in ("0", "0.01", "1"):
                xs = []
                ys = []
                errs = []
                for k in range(1, 28):
                    key = (k, bw, delay, loss)
                    xs.append(k)
                    if key not in t1:
                        ys.append(float("nan"))
                        errs.append(0.0)
                        continue
                    repeats = [warm_ms(item) for item in t2.get(key, [])
                               if warm_ms(item) is not None]
                    baseline = (bw, delay, loss) == (1000, "1ms", "0")
                    if baseline and repeats:
                        ys.append(statistics.mean(repeats) / 1000.0)
                    else:
                        ys.append(warm_ms(t1[key]) / 1000.0)
                    errs.append(statistics.stdev(repeats) / 1000.0 if len(repeats) > 1 else 0.0)
                baseline = (bw, delay, loss) == (1000, "1ms", "0")
                ax.errorbar(
                    xs, ys, yerr=errs, fmt="o-", markersize=2.5,
                    linewidth=2.5 if baseline else 1.3, capsize=2,
                    color="#111111" if baseline else loss_colors[loss],
                    label="baseline 1 Gbps/1 ms/0%" if baseline else loss_labels[loss],
                )
            for loss in ("0", "0.01", "1"):
                for k in failed.get((bw, delay, loss), []):
                    ax.plot(k, 0.02, marker="x", linestyle="none", color="#c44e52",
                            transform=ax.get_xaxis_transform(), clip_on=False)
            ax.set_title(f"delay={delay}, bandwidth={bw} Mbps", fontsize=9)
            ax.set_xlim(0.5, 27.5)
            ax.set_xticks([1, 7, 14, 21, 27])
            ax.grid(alpha=0.25)
            if row_index == 2:
                ax.set_xlabel("k (stage 0 layers; stage 1 = 28-k)")
            if col_index == 0:
                ax.set_ylabel("warm e2e (s)")
    grid_axes[0][0].legend(fontsize=7, loc="best")
    grid_fig.suptitle(
        "Qwen3-0.6B INT4 PP-2 MiniNDN: warm-cache network sensitivity (provisional): x=k, y=warm e2e; "
        "rows=delay, columns=bandwidth, lines=loss\n"
        "baseline 1 Gbps/1 ms/0% highlighted; red x = T1 failed/missing",
        fontsize=13,
    )
    grid_fig.tight_layout(rect=(0, 0, 1, 0.95))
    grid_png = args.output.parent / "qwen06b-pp2-warm-e2e-grid.png"
    grid_fig.savefig(grid_png, dpi=180)
    grid_fig.savefig(grid_png.with_suffix(".svg"))
    print(f"wrote {grid_png} and {grid_png.with_suffix('.svg')}")

    # Single-panel view: x=network state (baseline first), y=warm e2e,
    # one colored line per partition k. Missing cells create real gaps.
    order = list(STATES)
    labels = [f"{bw}M/{delay}/{loss}%" for bw, delay, loss in order]
    one_fig, one_ax = plt.subplots(figsize=(18, 9))
    cmap = plt.cm.viridis
    norm = plt.Normalize(1, 27)
    for k in range(1, 28):
        ys = []
        for bw, delay, loss in order:
            key = (k, bw, delay, loss)
            if key not in t1:
                ys.append(float("nan"))
                continue
            repeats = [warm_ms(item) for item in t2.get(key, [])
                       if warm_ms(item) is not None]
            baseline = (bw, delay, loss) == (1000, "1ms", "0")
            if baseline and repeats:
                ys.append(statistics.mean(repeats) / 1000.0)
            else:
                ys.append(warm_ms(t1[key]) / 1000.0)
        one_ax.plot(range(len(order)), ys, color=cmap(norm(k)), linewidth=1.1,
                    marker="o", markersize=2.0, label=str(k))
    one_ax.axvspan(-0.45, 0.45, color="#999999", alpha=0.15)
    one_ax.text(0, 0.98, "baseline\n1Gbps/1ms/0%", ha="center", va="top",
                transform=one_ax.get_xaxis_transform(), fontsize=8)
    for state_index, (bw, delay, loss) in enumerate(order):
        for k in failed.get((bw, delay, loss), []):
            one_ax.plot(state_index, 0.02, marker="x", linestyle="none", color="#c44e52",
                        transform=one_ax.get_xaxis_transform(), clip_on=False)
    one_ax.set_xticks(range(len(order)))
    one_ax.set_xticklabels(labels, rotation=45, ha="right", fontsize=7)
    one_ax.set_ylabel("warm e2e (s)")
    one_ax.set_xlabel("network state (baseline first; remaining ordered by bandwidth, delay, loss)")
    one_ax.grid(alpha=0.25)
    one_ax.set_xlim(-0.5, len(order) - 0.5)
    sm = plt.cm.ScalarMappable(norm=norm, cmap=cmap)
    sm.set_array([])
    cbar = one_fig.colorbar(sm, ax=one_ax, pad=0.015)
    cbar.set_label("partition k (Stage 0 layers; Stage 1 = 28-k)")
    cbar.set_ticks([1, 7, 14, 21, 27])
    one_fig.suptitle(
        "Qwen3-0.6B INT4 PP-2 MiniNDN: warm-cache network sensitivity (provisional): one panel, colors = partition k\n"
        "x = network state (1 Gbps/1 ms/0% baseline first); y = warm e2e; gaps = failed/missing cells (red x)",
        fontsize=13,
    )
    one_fig.tight_layout(rect=(0, 0, 1, 0.94))
    one_png = args.output.parent / "qwen06b-pp2-warm-e2e-by-k.png"
    one_fig.savefig(one_png, dpi=180)
    one_fig.savefig(one_png.with_suffix(".svg"))
    print(f"wrote {one_png} and {one_png.with_suffix('.svg')}")

    # One panel in the canonical orientation: x=k, y=warm e2e, one curve per
    # network condition. Baseline is a bold black curve; loss changes linestyle.
    condition_fig, condition_ax = plt.subplots(figsize=(19, 9))
    colors = {
        (1000, "1ms"): "#1f77b4", (1000, "10ms"): "#2ca02c", (1000, "30ms"): "#17becf",
        (10, "1ms"): "#ff7f0e", (10, "10ms"): "#d62728", (10, "30ms"): "#9467bd",
    }
    linestyles = {"0": "-", "0.01": "--", "1": ":"}
    for bw, delay, loss in STATES:
        baseline = (bw, delay, loss) == (1000, "1ms", "0")
        ys = []
        errs = []
        for k in range(1, 28):
            key = (k, bw, delay, loss)
            if key not in t1:
                ys.append(float("nan"))
                errs.append(0.0)
                continue
            repeats = [warm_ms(item) for item in t2.get(key, [])
                       if warm_ms(item) is not None]
            validated = validation.get(key, [])
            if len(validated) >= 2:
                ys.append(statistics.mean(validated) / 1000.0)
                errs.append(statistics.stdev(validated) / 1000.0)
            elif baseline and repeats:
                ys.append(statistics.mean(repeats) / 1000.0)
                errs.append(statistics.stdev(repeats) / 1000.0 if len(repeats) > 1 else 0.0)
            else:
                ys.append(warm_ms(t1[key]) / 1000.0)
                errs.append(0.0)
        condition_ax.errorbar(
            list(range(1, 28)), ys, yerr=errs, fmt="o-", markersize=2.5, capsize=2,
            color="#111111" if baseline else colors[(bw, delay)],
            linestyle=linestyles[loss],
            linewidth=2.8 if baseline else 1.0,
            label=f"{'baseline ' if baseline else ''}{bw}M/{delay}/{loss}%",
        )
    for bw, delay, loss in STATES:
        for k in failed.get((bw, delay, loss), []):
            condition_ax.plot(k, 0.02, marker="x", linestyle="none", color="#c44e52",
                              transform=condition_ax.get_xaxis_transform(), clip_on=False)
    condition_ax.set_xlim(0.5, 27.5)
    condition_ax.set_xticks([1, 7, 14, 21, 27])
    condition_ax.set_xlabel("partition k (Stage 0 layers; Stage 1 = 28-k)")
    condition_ax.set_ylabel("warm e2e (s)")
    condition_ax.grid(alpha=0.25)
    condition_ax.legend(
        fontsize=10, ncol=1, loc="center left", bbox_to_anchor=(1.01, 0.5),
        labelspacing=2.25, handlelength=2.6, handletextpad=0.7,
        borderaxespad=0.0, frameon=True,
    )
    condition_fig.suptitle(
        "Qwen3-0.6B INT4 PP-2 MiniNDN: warm-cache network sensitivity (provisional): x=k, y=warm e2e, "
        "one curve per network condition\n"
        "black bold = baseline 1 Gbps/1 ms/0%; solid/dashed/dotted = 0/0.01/1% loss; "
        "cell means/error bars use 10 sequential repeats where available, otherwise T1 single; "
        "red x = failed/missing\n"
        f"exchange per 2-turn trial: {tensor_mean / 1048576:.3f} MiB activation tensor payload / "
        f"{wire_mean / 1048576:.3f} MiB NDN wire bytes (tensor transfers); 486 T1 cells",
        fontsize=13, linespacing=1.3,
    )
    condition_fig.tight_layout(rect=(0, 0, 1, 0.94))
    condition_png = args.output.parent / "qwen06b-pp2-warm-e2e-conditions.png"
    condition_fig.savefig(condition_png, dpi=180)
    condition_fig.savefig(condition_png.with_suffix(".svg"))
    print(f"wrote {condition_png} and {condition_png.with_suffix('.svg')}")

    volume_csv = args.output.parent / "qwen06b-pp2-exchange-volume.csv"
    with volume_csv.open("w", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=list(volume_rows[0]))
        writer.writeheader()
        writer.writerows(volume_rows)

    volume_fig, volume_ax = plt.subplots(figsize=(11, 5.5))
    ks = sorted(volume_by_k)
    tensor_k = [statistics.mean(item["tensor_bytes"] for item in volume_by_k[k]) / 1048576
                for k in ks]
    wire_k = [statistics.mean(item["wire_bytes"] for item in volume_by_k[k]) / 1048576
              for k in ks]
    wire_sd = [statistics.stdev(item["wire_bytes"] for item in volume_by_k[k]) / 1048576
               if len(volume_by_k[k]) > 1 else 0.0 for k in ks]
    volume_ax.plot(ks, tensor_k, color="#1f77b4", marker="o", markersize=3,
                   linewidth=1.5, label="activation tensor payload")
    volume_ax.errorbar(ks, wire_k, yerr=wire_sd, color="#d62728", marker="o",
                       markersize=3, linewidth=1.5, capsize=2,
                       label="NDN wire bytes (tensor transfers)")
    volume_ax.set_xlabel("partition k (Stage 0 layers; Stage 1 = 28-k)")
    volume_ax.set_ylabel("bytes per 2-turn trial (MiB, 1 MiB = 2^20 B)")
    volume_ax.set_xlim(0.5, 27.5)
    volume_ax.set_xticks([1, 7, 14, 21, 27])
    volume_ax.grid(alpha=0.25)
    volume_ax.legend(fontsize=7, ncol=1, loc="upper left", bbox_to_anchor=(1.01, 1.0))
    volume_fig.suptitle(
        "Qwen3-0.6B INT4 PP-2 MiniNDN: exchanged data volume per 2-turn trial (T1, mean over 18 network states per k)\n"
        f"overall mean: activation tensor payload {tensor_mean / 1048576:.3f} MiB; "
        f"NDN wire bytes {wire_mean / 1048576:.3f} MiB; "
        f"provider control counters {control_mean / 1048576:.3f} MiB",
        fontsize=11,
    )
    volume_fig.tight_layout(rect=(0, 0, 1, 0.90))
    volume_png = args.output.parent / "qwen06b-pp2-exchange-volume.png"
    volume_fig.savefig(volume_png, dpi=180)
    volume_fig.savefig(volume_png.with_suffix(".svg"))
    print(f"wrote {volume_png}, {volume_png.with_suffix('.svg')}, {volume_csv}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
