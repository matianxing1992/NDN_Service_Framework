#!/usr/bin/env python3
"""Compare fixed placement and signed live cache hints with installed toy Providers."""

from __future__ import annotations

import argparse
import csv
import json
import os
from pathlib import Path
import runpy
from statistics import mean

from run_semantic_cache_provider_smoke import DEFAULT_PROMPTS, percentile


def summarize_selection(prompts, groups, receipt):
    if receipt["status"] != "PASS":
        raise RuntimeError("native selection campaign did not pass its oracle")
    patterns = {prompt: label
                for label, group in zip(("weather-forecast", "semantic-cache", "distributed-inference"),
                                        groups)
                for prompt in group}
    rows = {item["round"]: item for item in receipt["rounds"]}
    results, summaries = [], []
    for policy in ("first-provider", "semantic-cache-aware"):
        backend_calls = 0
        policy_rows = []
        for index, prompt in enumerate(prompts):
            row = rows[f"{policy}-{index}"]
            cache_status = row["cacheStatus"]
            backend_calls += cache_status == "miss"
            policy_rows.append({
                "policy": policy, "index": index, "prompt": prompt,
                "selected_provider": row["provider"], "semantic_pattern_id": patterns[prompt],
                "cache_status": cache_status, "latency_ms": row["wallSeconds"] * 1000,
                "backend_calls": backend_calls,
            })
        results.extend(policy_rows)
        latencies = [row["latency_ms"] for row in policy_rows]
        summaries.append({
            "policy": policy, "requests": len(policy_rows),
            "hits": len(policy_rows) - backend_calls, "misses": backend_calls,
            "backend_calls": backend_calls,
            "hit_ratio": (len(policy_rows) - backend_calls) / len(policy_rows),
            "avg_latency_ms": mean(latencies), "p50_latency_ms": percentile(latencies, 0.50),
            "p95_latency_ms": percentile(latencies, 0.95),
        })
    return results, summaries


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path, help="installed native stack prefix")
    parser.add_argument("--output-dir", required=True, type=Path, help="new evidence directory")
    parser.add_argument("--prompts", default="|".join(DEFAULT_PROMPTS))
    parser.add_argument("--backend-delay-ms", type=int, default=5)
    parser.add_argument("--max-tokens", type=int, default=64)
    parser.add_argument("--warm-provider", choices=("provider-a", "provider-b"), default="provider-b")
    parser.add_argument("--metrics-csv", type=Path)
    parser.add_argument("--summary-json", type=Path)
    args = parser.parse_args()
    prompts = [item.strip() for item in args.prompts.split("|") if item.strip()]
    if args.backend_delay_ms < 0 or args.max_tokens < 1:
        parser.error("backend delay must be nonnegative and max tokens must be positive")
    if os.geteuid() != 0:
        parser.error("MiniNDN requires root")
    os.umask(0o077)
    root = Path(__file__).resolve().parents[4]
    fixture = runpy.run_path(str(root / "tests/minindn/run-spec236-llama-chat.py"))
    receipt = fixture["run_cache_selection_campaign"](
        args.prefix.resolve(strict=True), args.output_dir.resolve(), prompts, args.max_tokens,
        backend_delay_ms=args.backend_delay_ms, warm_provider=args.warm_provider)
    results, summaries = summarize_selection(prompts, fixture["CACHE_GROUPS"], receipt)
    if args.metrics_csv:
        args.metrics_csv.parent.mkdir(parents=True, exist_ok=True)
        with args.metrics_csv.open("w", encoding="utf-8", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=results[0].keys())
            writer.writeheader()
            writer.writerows(results)
    if args.summary_json:
        args.summary_json.parent.mkdir(parents=True, exist_ok=True)
        args.summary_json.write_text(json.dumps(summaries, indent=2) + "\n", encoding="utf-8")
    for summary in summaries:
        print("LLAMA_SERVER_SEMANTIC_CACHE_SELECTION_CAMPAIGN_SUMMARY",
              " ".join(f"{key}={value:.3f}" if isinstance(value, float) else f"{key}={value}"
                       for key, value in summary.items()), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
