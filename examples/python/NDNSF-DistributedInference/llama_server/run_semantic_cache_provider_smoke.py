#!/usr/bin/env python3
"""Measure cache hits and HTTP calls from the installed native Provider on MiniNDN."""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import runpy
from dataclasses import asdict, dataclass
from pathlib import Path


DEFAULT_PROMPTS = [
    "Will it rain in Memphis tomorrow?",
    "Give me tomorrow's Memphis weather forecast.",
    "Explain NDNSF semantic cache.",
    "How does NDNSF cache similar LLM answers?",
    "Tell me how distributed inference works.",
    "Explain distributed inference with providers.",
    "Will it rain in Memphis tomorrow?",
    "How does NDNSF cache similar LLM answers?",
]


@dataclass(frozen=True)
class SmokeRequestResult:
    index: int
    prompt: str
    semantic_pattern_id: str
    cache_status: str
    provider_backend_calls: int
    latency_ms: float
    response_bytes: int


@dataclass(frozen=True)
class SmokeSummary:
    count: int
    hits: int
    misses: int
    backend_calls: int
    hit_ratio: float
    token_saving_ratio: float
    avg_latency_ms: float
    p50_latency_ms: float
    p95_latency_ms: float


def percentile(values: list[float], pct: float) -> float:
    if not values:
        return 0.0
    if len(values) == 1:
        return values[0]
    ordered = sorted(values)
    index = (len(ordered) - 1) * pct
    lower = int(index)
    upper = min(lower + 1, len(ordered) - 1)
    if lower == upper:
        return ordered[lower]
    weight = index - lower
    return ordered[lower] * (1.0 - weight) + ordered[upper] * weight


def summarize_cache_smoke(prompts, max_tokens, groups, receipt):
    rows = receipt["rounds"]
    counts = receipt["responseCache"]
    if receipt["status"] != "PASS" or len(rows) != len(prompts):
        raise RuntimeError("incomplete native cache smoke receipt")
    patterns = {
        prompt: label
        for label, group in zip(("weather-forecast", "semantic-cache", "distributed-inference"),
                                groups)
        for prompt in group
    }
    results = []
    calls = 0
    for index, (prompt, row) in enumerate(zip(prompts, rows)):
        calls += row["cacheStatus"] == "miss"
        results.append(SmokeRequestResult(
            index=index,
            prompt=prompt,
            semantic_pattern_id=patterns.get(prompt, "general-chat"),
            cache_status=row["cacheStatus"],
            provider_backend_calls=calls,
            latency_ms=row["wallSeconds"] * 1000,
            response_bytes=row["responseBytes"],
        ))
    if calls != counts["backendChatCalls"] or counts["hits"] != len(results) - calls:
        raise RuntimeError("native cache smoke receipt counts disagree")
    latencies = [item.latency_ms for item in results]
    # Retain the historical estimate from the requested decode limit and word count.
    # The toy HTTP peer does not produce token-usage statistics.
    estimated_tokens = sum(max(1, len(prompt.replace("?", " ").split())) + max_tokens
                           for prompt in prompts)
    summary = SmokeSummary(
        count=len(results),
        hits=counts["hits"],
        misses=counts["misses"],
        backend_calls=counts["backendChatCalls"],
        hit_ratio=counts["hits"] / len(results),
        token_saving_ratio=counts["hits"] * max_tokens / estimated_tokens,
        avg_latency_ms=sum(latencies) / len(latencies),
        p50_latency_ms=percentile(latencies, 0.50),
        p95_latency_ms=percentile(latencies, 0.95),
    )
    return results, summary


def write_metrics_csv(path: str | Path, results: list[SmokeRequestResult]) -> None:
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    with target.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(asdict(results[0]).keys()))
        writer.writeheader()
        for item in results:
            writer.writerow(asdict(item))


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path, help="installed native stack prefix")
    parser.add_argument("--output-dir", required=True, type=Path, help="new evidence directory")
    parser.add_argument(
        "--prompts",
        default="|".join(DEFAULT_PROMPTS),
        help="Pipe-separated prompt list.",
    )
    parser.add_argument("--backend-delay-ms", type=float, default=5.0)
    parser.add_argument("--max-tokens", type=int, default=64)
    parser.add_argument("--metrics-csv", default="")
    parser.add_argument("--summary-json", default="")
    args = parser.parse_args(argv)

    prompts = [item.strip() for item in args.prompts.split("|") if item.strip()]
    if not prompts or any("\n" in prompt or "\r" in prompt for prompt in prompts):
        parser.error("--prompts must contain single-line prompts")
    if args.max_tokens <= 0:
        parser.error("--max-tokens must be positive")
    if not math.isfinite(args.backend_delay_ms) or args.backend_delay_ms < 0:
        parser.error("--backend-delay-ms must be finite and nonnegative")
    if os.geteuid() != 0:
        parser.error("MiniNDN requires root")
    root = Path(__file__).resolve().parents[4]
    experiment = runpy.run_path(str(root / "tests/minindn/run-spec236-llama-chat.py"))
    receipt = experiment["run_cache_smoke"](
        args.prefix.resolve(strict=True), args.output_dir.resolve(), prompts, args.max_tokens,
        backend_delay_ms=args.backend_delay_ms)
    results, summary = summarize_cache_smoke(prompts, args.max_tokens, experiment["CACHE_GROUPS"],
                                             receipt)
    if args.metrics_csv:
        write_metrics_csv(args.metrics_csv, results)
    if args.summary_json:
        target = Path(args.summary_json)
        target.parent.mkdir(parents=True, exist_ok=True)
        report = dict(asdict(summary), latency_scope="requester wall time",
                      token_saving_ratio_basis="estimated from requested decode limit and word count")
        target.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    for item in results:
        print(
            "LLAMA_SERVER_SEMANTIC_CACHE_PROVIDER_SMOKE_RESULT",
            f"index={item.index}",
            f"pattern={item.semantic_pattern_id}",
            f"status={item.cache_status}",
            f"backend_calls={item.provider_backend_calls}",
            f"latency_ms={item.latency_ms:.3f}",
            flush=True,
        )
    print(
        "LLAMA_SERVER_SEMANTIC_CACHE_PROVIDER_SMOKE_SUMMARY",
        f"count={summary.count}",
        f"hits={summary.hits}",
        f"misses={summary.misses}",
        f"backend_calls={summary.backend_calls}",
        f"hit_ratio={summary.hit_ratio:.3f}",
        f"token_saving_ratio={summary.token_saving_ratio:.3f}",
        f"avg_latency_ms={summary.avg_latency_ms:.3f}",
        f"p50_latency_ms={summary.p50_latency_ms:.3f}",
        f"p95_latency_ms={summary.p95_latency_ms:.3f}",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
