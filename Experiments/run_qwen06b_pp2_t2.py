#!/usr/bin/env python3
"""Run Spec 290 T2 stability repeats after the T1 matrix has completed.

T2 repeats the baseline network for all 27 splits three times and repeats the
best and worst T1 split for each non-baseline network state three times. Each
repeat is a fresh MiniNDN deployment using the already-populated shared
per-k Provider artifact cache. The native deployment owner and oracle remain
the authority for execution and verification.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import run_qwen06b_pp2_matrix as matrix


def t1_warm_ms(result: dict) -> float | None:
    for turn in result.get("turns", []):
        if turn.get("turn") == 1 and turn.get("wall_ms") is not None:
            return float(turn["wall_ms"])
    return None


def load_t1(results_root: Path) -> dict[tuple[int, int, str, str], dict]:
    cells = {}
    for path in sorted((results_root / "t1").glob("*/result.json")):
        result = json.loads(path.read_text())
        if result.get("status") != "COMPLETE":
            continue
        warm = t1_warm_ms(result)
        if warm is None:
            continue
        key = (int(result["k"]), int(result["bandwidth_mbps"]),
               str(result["delay"]), str(result["loss_percent"]))
        cells[key] = result
    return cells


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--results-root", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/matrix-results"))
    parser.add_argument("--profiles-root", type=Path,
                        default=Path("/home/tma1/NDN/spec290-work/matrix-profiles"))
    parser.add_argument("--work-base", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/matrix"))
    parser.add_argument("--cache-base", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/shared-caches"))
    parser.add_argument("--prefix", type=Path, default=Path("/usr/local"))
    parser.add_argument("--asset-manifest", type=Path,
                        default=Path("/home/tma1/ndn-assets/qwen3-0.6b-int4-v1/asset-manifest.json"))
    parser.add_argument("--model-cache", type=Path,
                        default=Path("/home/tma1/.cache/ndnsf-di/models"))
    parser.add_argument("--source-cache-base", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/source-caches"))
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--workers", type=int, default=1)
    parser.add_argument("--force", action="store_true")
    parser.add_argument("--ack-timeout-ms", type=int, default=5000,
                        help="ACK collection window passed to deployment preparation (default 5000)")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("run this T2 driver as root")
    cells = load_t1(args.results_root)
    if not cells:
        parser.error("no complete T1 results; run T1 first")
    selection = {"schema": "ndnsf-spec290-t2-selection-v1", "repeats": args.repeats,
                 "baseline": [], "network": []}
    tasks = []
    baseline = (1000, "1ms", "0")
    for k in range(1, 28):
        for repeat in range(1, args.repeats + 1):
            tasks.append((k, baseline, repeat, "baseline"))
            selection["baseline"].append(matrix.cell_name(k, baseline))
    for state in matrix.STATES:
        if state == baseline:
            continue
        candidates = [(key[0], t1_warm_ms(value), value) for key, value in cells.items()
                      if key[1:] == state]
        if not candidates:
            continue
        ordered = sorted(candidates, key=lambda item: (item[1], item[0]))
        best = ordered[0]
        worst = ordered[-1]
        for label, item in (("best", best), ("worst", worst)):
            if label == "worst" and item[0] == best[0]:
                continue
            selection["network"].append({
                "k": item[0], "bandwidth_mbps": state[0], "delay": state[1],
                "loss_percent": state[2], "label": label,
                "t1_warm_ms": item[1],
            })
            for repeat in range(1, args.repeats + 1):
                tasks.append((item[0], state, repeat, label))
    args.work_base.mkdir(parents=True, exist_ok=True)
    args.results_root.mkdir(parents=True, exist_ok=True)
    args.cache_base.mkdir(parents=True, exist_ok=True)
    args.source_cache_base.mkdir(parents=True, exist_ok=True)
    matrix.write_json(args.results_root / "t2-selection.json", selection)

    def one(task):
        k, state, repeat, label = task
        cell = matrix.cell_name(k, state)
        phase = f"t2-r{repeat}"
        final = args.results_root / phase / cell / "result.json"
        if final.is_file() and not args.force:
            old = json.loads(final.read_text())
            if old.get("status") == "COMPLETE":
                old["t2_label"] = label
                old["t2_repeat"] = repeat
                return old
        attempts = []
        for attempt in (1, 2):
            result = matrix.run_attempt(
                k, state, profiles_root=args.profiles_root, work_base=args.work_base,
                results_root=args.results_root, cache_base=args.cache_base,
                prefix=args.prefix, asset_manifest=args.asset_manifest,
                model_cache=args.model_cache, source_cache_base=args.source_cache_base,
                phase=phase, attempt=attempt, cache_mode="warm-shared-cache",
                ack_timeout_ms=args.ack_timeout_ms)
            attempts.append(result)
            if result["status"] == "COMPLETE":
                break
        final_result = dict(attempts[-1])
        final_result["attempts"] = [{"attempt": row["attempt"], "status": row["status"],
                                     "failure": row.get("failure")} for row in attempts]
        final_result["t2_label"] = label
        final_result["t2_repeat"] = repeat
        matrix.write_json(final, final_result)
        return final_result

    failures = []
    if args.workers <= 1:
        results = [one(task) for task in tasks]
    else:
        # A worker owns one k at a time. Repeats of the same cell share the
        # same MiniNDN host names, so they must not run concurrently; different
        # k values have disjoint hosts and can run in parallel.
        groups = {}
        for task in tasks:
            groups.setdefault(task[0], []).append(task)
        def run_group(group):
            return [one(task) for task in group]
        results = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as pool:
            futures = [pool.submit(run_group, group) for group in groups.values()]
            for future in concurrent.futures.as_completed(futures):
                try:
                    results.extend(future.result())
                except Exception as error:
                    print(f"T2 worker raised: {error}", file=sys.stderr, flush=True)
                    failures.append(str(error))
    for result in results:
        if result.get("status") != "COMPLETE":
            failures.append(result.get("cell", "unknown"))
    print(f"t2 tasks={len(tasks)} failures={len(failures)}", flush=True)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
