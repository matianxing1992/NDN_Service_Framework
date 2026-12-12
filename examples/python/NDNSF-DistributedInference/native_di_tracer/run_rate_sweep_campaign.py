#!/usr/bin/env python3
"""Sweep NativeTracer target RPS planner evidence and optional MiniNDN auto runs."""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
from pathlib import Path
import subprocess
import sys
from typing import Any

from run_llm_full_network_campaign import native_cases, run_campaign


ROOT = Path(__file__).resolve().parent
PLAN_TRACER = ROOT / "plan_tracer.py"
SHARED = "shared-backbone-current"
SINGLE = "single-provider-serial"
RATE_SWEEP_PROFILE_FIELDS = {
    "out": "out_root",
    "target_rps": "target_rps_list",
    "provider_check_timeout": "provider_check_timeout",
    "activation_pad_bytes": "activation_pad_bytes",
    "role_execution_delay_ms": "role_execution_delay_ms",
    "requests": "requests",
    "concurrency": "concurrency",
}


def parse_float_list(raw: str) -> list[float]:
    values: list[float] = []
    for item in raw.split(","):
        text = item.strip()
        if not text:
            continue
        value = float(text)
        if value < 0.0:
            raise SystemExit("RPS values must be non-negative")
        values.append(value)
    return values


def load_json_file(path: str) -> dict[str, Any]:
    if not path:
        return {}
    with Path(path).expanduser().open(encoding="utf-8") as fh:
        return json.load(fh)


def native_tracer_section(payload: dict[str, Any]) -> dict[str, Any]:
    profile = payload.get("profile") if isinstance(payload.get("profile"), dict) else payload
    distributed = profile.get("distributed_inference", {})
    native = distributed.get("native_tracer", {})
    if not isinstance(native, dict):
        return {}
    return native if native.get("enabled", False) else {}


def runtime_profile_defaults(runtime_profile: str, runtime_resolved: str) -> dict[str, Any]:
    defaults: dict[str, Any] = {}
    for source in [runtime_profile, runtime_resolved]:
        section = native_tracer_section(load_json_file(source))
        for key, dest in RATE_SWEEP_PROFILE_FIELDS.items():
            if key not in section:
                continue
            value = section[key]
            if dest == "out_root":
                defaults[dest] = str(Path(str(value)) / "rate-sweep")
            elif dest == "target_rps_list" and float(value) > 0.0:
                defaults[dest] = str(value)
            else:
                defaults[dest] = value
    return defaults


def default_value(defaults: dict[str, Any], key: str, fallback):
    return defaults.get(key, fallback)


def rps_dir_name(value: float) -> str:
    text = f"{value:.3f}".rstrip("0").rstrip(".") or "0"
    return "rps-" + text.replace(".", "p")


def write_csv(path: Path, rows: list[dict[str, Any]]) -> None:
    if not rows:
        return
    with path.open("w", encoding="utf-8", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)


def candidate_cost(evidence: dict[str, Any], candidate_id: str) -> dict[str, Any]:
    for candidate in evidence.get("candidates", []):
        if candidate.get("id") == candidate_id:
            return dict(candidate.get("cost", {}) or {})
    raise RuntimeError(f"candidate not found: {candidate_id}")


def run_planner(out_root: Path,
                target_rps: float,
                role_execution_delay_ms: float,
                activation_pad_bytes: int,
                concurrency: int) -> dict[str, Any]:
    run_dir = out_root / "planner" / rps_dir_name(target_rps)
    run_dir.mkdir(parents=True, exist_ok=True)
    summary_path = run_dir / "summary.json"
    subprocess.run(
        [
            "python3", str(PLAN_TRACER),
            "--out", str(run_dir),
            "--summary-json", str(summary_path),
            "--runtime-candidate", SHARED,
            "--activation-pad-bytes", str(activation_pad_bytes),
            "--role-execution-delay-ms", str(role_execution_delay_ms),
            "--workload-concurrency", str(concurrency),
            "--target-rps", str(target_rps),
        ],
        cwd=str(ROOT),
        check=True,
    )
    evidence_path = run_dir / "planner-optimization.json"
    evidence = json.loads(evidence_path.read_text(encoding="utf-8"))
    shared = candidate_cost(evidence, SHARED)
    single = candidate_cost(evidence, SINGLE)
    recommended = str(evidence.get("plannerRecommendedCandidate", {}).get("id", ""))
    return {
        "targetRps": target_rps,
        "recommendedCandidate": recommended,
        "sharedTotalEstimatedMs": shared["totalEstimatedMs"],
        "singleTotalEstimatedMs": single["totalEstimatedMs"],
        "sharedProviderMaxUtilization": shared["providerMaxUtilization"],
        "singleProviderMaxUtilization": single["providerMaxUtilization"],
        "sharedProviderCapacityQueuePressureMs": shared[
            "providerCapacityQueuePressureMs"],
        "singleProviderCapacityQueuePressureMs": single[
            "providerCapacityQueuePressureMs"],
        "sharedDependencyByteRateMbps": shared["dependencyByteRateMbps"],
        "singleDependencyByteRateMbps": single["dependencyByteRateMbps"],
        "sharedDependencyMaxLinkUtilization": shared["dependencyMaxLinkUtilization"],
        "singleDependencyMaxLinkUtilization": single["dependencyMaxLinkUtilization"],
        "sharedDependencyRatePressureMs": shared["dependencyRatePressureMs"],
        "singleDependencyRatePressureMs": single["dependencyRatePressureMs"],
        "sharedProviderReadyQueuePressureMs": shared["providerReadyQueuePressureMs"],
        "singleProviderReadyQueuePressureMs": single["providerReadyQueuePressureMs"],
        "evidence": str(evidence_path),
    }


def main(argv: list[str] | None = None) -> int:
    pre_parser = argparse.ArgumentParser(add_help=False)
    pre_parser.add_argument("--runtime-profile", default="")
    pre_parser.add_argument("--runtime-resolved", default="")
    pre_args, _ = pre_parser.parse_known_args(argv)
    profile_defaults = runtime_profile_defaults(pre_args.runtime_profile, pre_args.runtime_resolved)

    parser = argparse.ArgumentParser(parents=[pre_parser])
    parser.add_argument("--out-root", default=default_value(profile_defaults, "out_root", ""))
    parser.add_argument("--target-rps-list",
                        default=default_value(profile_defaults, "target_rps_list", "0,1,2,4,8"))
    parser.add_argument("--minindn-rps-list", default="",
                        help="Expected arrival rates in the native case manifest (0 for closed-loop)")
    parser.add_argument("--minindn-case-manifest", type=Path,
                        help="Run installed native MiniNDN deployments with output references")
    parser.add_argument("--minindn-timeout", type=float, default=1800)
    parser.add_argument("--activation-pad-bytes", type=int,
                        default=default_value(profile_defaults, "activation_pad_bytes", 0))
    parser.add_argument("--role-execution-delay-ms", type=float,
                        default=default_value(profile_defaults, "role_execution_delay_ms", 75.0))
    parser.add_argument("--requests", type=int,
                        default=default_value(profile_defaults, "requests", 4))
    parser.add_argument("--concurrency", type=int,
                        default=default_value(profile_defaults, "concurrency", 4))
    args = parser.parse_args(argv)
    if not args.out_root:
        raise SystemExit("--out-root is required unless provided by --runtime-profile/--runtime-resolved")

    if args.activation_pad_bytes < 0:
        raise SystemExit("--activation-pad-bytes must be non-negative")
    if args.role_execution_delay_ms < 0.0:
        raise SystemExit("--role-execution-delay-ms must be non-negative")
    if args.requests <= 0 or args.concurrency <= 0:
        raise SystemExit("--requests and --concurrency must be positive")
    if args.concurrency > args.requests:
        args.concurrency = args.requests

    out_root = Path(args.out_root).resolve()
    out_root.mkdir(parents=True, exist_ok=True)
    planner_rps = parse_float_list(args.target_rps_list)
    minindn_rps = parse_float_list(args.minindn_rps_list)

    trials = []
    if minindn_rps and not args.minindn_case_manifest:
        parser.error("--minindn-rps-list requires --minindn-case-manifest")
    if args.minindn_case_manifest:
        if os.geteuid() != 0 or not 0 < args.minindn_timeout < float("inf"):
            parser.error("native MiniNDN requires its uid and a positive finite timeout")
        trials = list(native_cases(args.minindn_case_manifest.resolve(strict=True)))
        configured_rates = [1000 / trial[2]["interval_ms"] if trial[2]["mode"] == "open-loop"
                            else 0 for trial in trials]
        if minindn_rps and (len(minindn_rps) != len(configured_rates) or any(
                not math.isclose(requested, actual, abs_tol=0.001)
                for requested, actual in zip(minindn_rps, configured_rates))):
            parser.error("--minindn-rps-list differs from the native arrival rates")
        minindn_rps = configured_rates

    planner_rows = [
        run_planner(
            out_root,
            target_rps,
            args.role_execution_delay_ms,
            args.activation_pad_bytes,
            args.concurrency,
        )
        for target_rps in planner_rps
    ]
    minindn_rows = run_campaign(trials, out_root / "minindn", args.minindn_timeout) if trials else []

    planner_csv = out_root / "rate-planner-sweep.csv"
    minindn_csv = out_root / "rate-minindn-sweep.csv"
    write_csv(planner_csv, planner_rows)
    write_csv(minindn_csv, minindn_rows)
    summary = {
        "targetRpsList": planner_rps,
        "minindnRpsList": minindn_rps,
        "requests": args.requests,
        "concurrency": args.concurrency,
        "activationPadBytes": args.activation_pad_bytes,
        "roleExecutionDelayMs": args.role_execution_delay_ms,
        "runtimeProfile": {
            "profile": args.runtime_profile,
            "resolved": args.runtime_resolved,
        },
        "plannerCsv": str(planner_csv),
        "minindnCsv": str(minindn_csv) if minindn_rows else "",
        "planner": planner_rows,
        "minindn": minindn_rows,
    }
    (out_root / "rate-sweep-summary.json").write_text(
        json.dumps(summary, indent=2, sort_keys=True) + "\n",
        encoding="utf-8")
    if any(row["status"] != "SUCCESS" for row in minindn_rows):
        return 1
    print("NDNSF_DI_NATIVE_TRACER_RATE_SWEEP_OK")
    print(json.dumps(summary, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
