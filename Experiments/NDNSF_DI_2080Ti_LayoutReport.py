#!/usr/bin/env python3
"""Summarize one spec 280 NDNSF-DI deployment run from native evidence only.

The script reads the deployment JSON, the terminal state file and the native
requester/provider statistics of one boot. It does not run inference, launch
Mininet, rewrite evidence or recompute business results.
"""

from __future__ import annotations

import argparse
from collections import Counter
import json
from pathlib import Path
import sys


def load_jsonl(path):
    rows = []
    try:
        with path.open(encoding="utf-8") as stream:
            for line in stream:
                line = line.strip()
                if line:
                    rows.append(json.loads(line))
    except FileNotFoundError:
        return []
    return rows


def ms(start, end):
    if not start or not end:
        return None
    return round((end - start) / 1e6, 1)


def summarize(deployment_path, boot_dir):
    deployment = json.loads(Path(deployment_path).read_text())
    deployment_id = deployment["deployment_id"]
    state_path = Path(deployment["storage"]["state_root"]) / deployment_id / "state.json"
    state = json.loads(state_path.read_text()) if state_path.is_file() else {}
    boot = Path(boot_dir)
    summary = {
        "deployment_id": deployment_id,
        "profile": deployment["requester"].get("catalog", {}).get("model", {}).get("model_name"),
        "platform": deployment["platform"]["kind"],
        "release_prefix": deployment["release"]["prefix"],
        "configuration_sha256": state.get("configuration_sha256"),
        "execution": state.get("execution"),
        "failure": state.get("failure"),
        "turns": [],
        "providers": {},
        "ort_profiles": len(list(boot.glob("*-ort-profile*.json"))),
    }
    for index, row in enumerate(load_jsonl(boot / "requester-statistics.jsonl")):
        submit = row.get("requestSubmittedSteadyNs")
        summary["turns"].append({
            "turn": index,
            "completed": row.get("completed"),
            "events": row.get("observedEvents"),
            "first_token_ms": ms(submit, row.get("firstTokenEmittedSteadyNs")),
            "last_token_ms": ms(submit, row.get("lastTokenEmittedSteadyNs")),
            "finish_ms": ms(submit, row.get("finishedSteadyNs")),
            "inter_token_p50_ms": (round(row["interTokenEmissionP50Ns"] / 1e6, 2)
                                   if row.get("interTokenEmissionP50Ns") else None),
            "requester_cpu_ms": (round(row["finishedProcessCpuNs"] / 1e6, 1)
                                 if row.get("finishedProcessCpuNs") else None),
        })
    for path in sorted(boot.glob("provider-*-statistics.jsonl")):
        rows = load_jsonl(path)
        provider = path.name.split("-statistics.jsonl")[0]
        entry = {"records": len(rows)}
        for row in rows:
            evidence = row.get("finalExecutionEvidence")
            if not evidence:
                continue
            assignments = evidence.get("nodeProviderAssignments") or []
            providers = Counter(item.get("provider") for item in assignments)
            stats = row.get("workStatistics") or {}
            transfers = stats.get("transfers") or []
            entry.update({
                "role": row.get("role"),
                "epochs": row.get("epochsExecuted"),
                "runner": evidence.get("runnerKind"),
                "runtime": evidence.get("runtimeVersion"),
                "cuda_model_nodes": providers.get("CUDAExecutionProvider", 0),
                "cpu_model_nodes": providers.get("CPUExecutionProvider", 0),
                "declared_cpu_nodes": evidence.get("declaredCpuFallbackNodes") or {},
                "cpu_fallback_used": evidence.get("cpuFallbackUsed"),
                "wire_bytes_observed": sum(int(item.get("wireBytes") or 0)
                                           for item in transfers),
                "transfers": len(transfers),
                "peak_rss_bytes": (row.get("runtimeMetrics") or [{}])[-1].get(
                    "peakRssBytes") if row.get("runtimeMetrics") else None,
            })
        summary["providers"][provider] = entry
    return summary


def render(summary):
    lines = [
        "# Spec 280 run summary",
        "",
        f"- deployment: `{summary['deployment_id']}`",
        f"- release prefix: `{summary['release_prefix']}`",
        f"- configuration: `{summary['configuration_sha256']}`",
        f"- execution: **{summary['execution']}**, failure: `{summary['failure']}`",
        f"- ORT profile files: {summary['ort_profiles']}",
        "",
        "| Turn | completed | events | first token ms | last token ms | finish ms | inter-token P50 ms | requester CPU ms |",
        "| --- | --- | --- | --- | --- | --- | --- | --- |",
    ]
    for turn in summary["turns"]:
        lines.append("| {turn} | {completed} | {events} | {first} | {last} | {finish} | {p50} | {cpu} |".format(
            turn=turn["turn"], completed=turn["completed"], events=turn["events"],
            first=turn["first_token_ms"], last=turn["last_token_ms"], finish=turn["finish_ms"],
            p50=turn["inter_token_p50_ms"], cpu=turn["requester_cpu_ms"]))
    lines += [
        "",
        "| Provider | role | epochs | runner | runtime | CUDA nodes | CPU nodes | declared CPU nodes | wire bytes |",
        "| --- | --- | --- | --- | --- | --- | --- | --- | --- |",
    ]
    for provider, entry in summary["providers"].items():
        lines.append("| {p} | {role} | {epochs} | {runner} | {runtime} | {cuda} | {cpu} | {declared} | {wire} |".format(
            p=provider, role=entry.get("role"), epochs=entry.get("epochs"),
            runner=entry.get("runner"), runtime=entry.get("runtime"),
            cuda=entry.get("cuda_model_nodes"), cpu=entry.get("cpu_model_nodes"),
            declared=json.dumps(entry.get("declared_cpu_nodes") or {}, sort_keys=True),
            wire=entry.get("wire_bytes_observed")))
    return "\n".join(lines) + "\n"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--deployment", type=Path, required=True)
    parser.add_argument("--boot-dir", type=Path, required=True,
                        help="evidence directory of one boot (contains *-statistics.jsonl)")
    parser.add_argument("--json", action="store_true", help="emit JSON instead of markdown")
    parser.add_argument("--output", type=Path, help="write the summary to this file")
    args = parser.parse_args(argv)
    summary = summarize(args.deployment, args.boot_dir)
    text = json.dumps(summary, indent=2, sort_keys=True) if args.json else render(summary)
    if args.output:
        args.output.write_text(text + ("" if text.endswith("\n") else "\n"))
    print(text, end="" if text.endswith("\n") else "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
