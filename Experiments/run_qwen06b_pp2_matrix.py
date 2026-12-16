#!/usr/bin/env python3
"""Run the Spec 290 Qwen3-0.6B INT4 PP-2 MiniNDN matrix.

The script is intended to be run as root. It prepares a fresh MiniNDN
deployment per cell, reuses a per-k Provider artifact cache after the cold
baseline cell has populated it, runs the two frozen turns with timing markers,
verifies the result with the installed C++ model-reference oracle, and stores
compact evidence under the selected results root.

This is an orchestration helper only: the installed native deployment owner
performs the actual MiniNDN launch, routing, execution, and cleanup.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
STATES = [
    (bw, delay, loss)
    for bw in (1000, 10)
    for delay in ("1ms", "10ms", "30ms")
    for loss in ("0", "0.01", "1")
]
BASELINE = (1000, "1ms", "0")


def cell_name(k: int, state: tuple[int, str, str]) -> str:
    bw, delay, loss = state
    return f"k{k:02d}-bw{bw}-d{delay}-l{loss}"


def write_json(path: Path, value: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n")


def command(argv: list[str], *, timeout: float, log: Path | None = None,
            cwd: Path | None = None) -> subprocess.CompletedProcess:
    if log is not None:
        log.parent.mkdir(parents=True, exist_ok=True)
        with log.open("wb") as output:
            return subprocess.run(argv, cwd=str(cwd) if cwd else None,
                                  stdout=output, stderr=subprocess.STDOUT,
                                  timeout=timeout, check=False)
    return subprocess.run(argv, cwd=str(cwd) if cwd else None,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=timeout, text=True, check=False)


def parse_requester_stats(path: Path) -> list[dict]:
    turns = []
    if not path.is_file():
        return turns
    for line in path.read_text(errors="replace").splitlines():
        if not line.strip():
            continue
        row = json.loads(line)
        if row.get("type") != "request":
            continue
        start = row.get("startedSteadyNs")
        finish = row.get("finishedSteadyNs")
        first = row.get("firstTokenEmittedSteadyNs")
        wall = None if start is None or finish is None else (finish - start) / 1e6
        ttft = None if start is None or first is None else (first - start) / 1e6
        cpu = None
        if row.get("startedProcessCpuNs") is not None and row.get("finishedProcessCpuNs") is not None:
            cpu = (row["finishedProcessCpuNs"] - row["startedProcessCpuNs"]) / 1e9
        turns.append({
            "turn": row.get("turn"),
            "completed": row.get("completed"),
            "wall_ms": wall,
            "ttft_ms": ttft,
            "cpu_seconds": cpu,
            "requestId": row.get("requestId"),
            "planDigest": row.get("planDigest"),
            "observedEvents": row.get("observedEvents"),
            "tokenStats": {
                "firstTokenEmittedSteadyNs": first,
                "lastTokenEmittedSteadyNs": row.get("lastTokenEmittedSteadyNs"),
                "interTokenP50Ns": row.get("interTokenEmissionP50Ns"),
                "interTokenP95Ns": row.get("interTokenEmissionP95Ns"),
            },
        })
    return turns


def copy_attempt_evidence(work_root: Path, attempt_dir: Path, state: dict) -> dict:
    attempt_dir.mkdir(parents=True, exist_ok=True)
    evidence = Path(state.get("evidence_root", ""))
    copied = []
    if evidence.is_dir():
        for name in ("configuration.json", "operation.json", "requester.json",
                     "requester.log", "provider-0.log", "provider-1.log",
                     "controller.log", "authority.log",
                     "requester-statistics.jsonl",
                     "provider-0-statistics.jsonl",
                     "provider-1-statistics.jsonl"):
            source = evidence / name
            if source.is_file():
                shutil.copy2(source, attempt_dir / name)
                copied.append(name)
    for name in ("turn-0-output.json", "turn-1-output.json"):
        source = work_root / "evidence" / name
        if source.is_file():
            shutil.copy2(source, attempt_dir / name)
            copied.append(name)
    for name in ("deployment.json", "frozen-inputs.json"):
        source = work_root / name
        if source.is_file():
            shutil.copy2(source, attempt_dir / name)
            copied.append(name)
    state_path = work_root / "state" / state.get("deployment_id", "") / "state.json"
    if state_path.is_file():
        shutil.copy2(state_path, attempt_dir / "state.json")
        copied.append("state.json")
    return {"directory": str(attempt_dir), "files": copied}


def run_attempt(k: int, state_spec: tuple[int, str, str], *,
                profiles_root: Path, work_base: Path, results_root: Path,
                cache_base: Path, prefix: Path, asset_manifest: Path,
                model_cache: Path, source_cache_base: Path, phase: str, attempt: int,
                cache_mode: str, ack_timeout_ms: int = 1000) -> dict:
    bw, delay, loss = state_spec
    cell = cell_name(k, state_spec)
    profile_dir = profiles_root / cell
    shared_cache = cache_base / f"pp{k:02d}"
    shared_cache.mkdir(parents=True, exist_ok=True)
    os.chmod(shared_cache, 0o700)
    work_root = work_base / phase / f"{cell}-a{attempt}"
    if work_root.exists():
        shutil.rmtree(work_root)
    work_root.parent.mkdir(parents=True, exist_ok=True)
    attempt_dir = results_root / phase / cell / f"attempt-{attempt}"
    attempt_dir.mkdir(parents=True, exist_ok=True)
    result = {
        "schema": "ndnsf-spec290-cell-result-v1",
        "phase": phase,
        "cell": cell,
        "k": k,
        "bandwidth_mbps": bw,
        "delay": delay,
        "loss_percent": loss,
        "attempt": attempt,
        "cache_mode": cache_mode,
        "ack_timeout_ms": ack_timeout_ms,
        "profile": str(profile_dir),
        "work_root": str(work_root),
        "shared_cache": str(shared_cache),
        "status": "PREPARING",
    }
    prepare_log = attempt_dir / "prepare.log"
    up_log = attempt_dir / "cluster-up.log"
    oracle_log = attempt_dir / "oracle.log"
    check_log = attempt_dir / "cluster-check.log"
    if not (profile_dir / "profile.json").is_file():
        result.update(status="FAILED", failure="missing-profile")
        write_json(attempt_dir / "result.json", result)
        return result
    per_k_model_cache = source_cache_base / f"pp{k:02d}"
    per_k_model_cache.mkdir(parents=True, exist_ok=True)
    os.chmod(per_k_model_cache, 0o700)
    if not any((p / "cache-identity.json").is_file() for p in per_k_model_cache.iterdir() if p.is_dir()):
        for entry in model_cache.iterdir():
            if entry.is_dir() and (entry / "cache-identity.json").is_file():
                shutil.copytree(entry, per_k_model_cache / entry.name, copy_function=os.link)
    prepare = command([
        sys.executable, str(REPO / "Experiments/prepare-native-deployment.py"),
        "--local-profile-file", str(profile_dir / "profile.json"),
        "--prefix", str(prefix), "--asset-manifest", str(asset_manifest),
        "--model-cache-dir", str(per_k_model_cache), "--work-root", str(work_root),
        "--namespace", f"/spec290/m{k:02d}", "--offline",
        "--ack-timeout-ms", str(ack_timeout_ms),
    ], timeout=600, log=prepare_log, cwd=REPO)
    result["prepare_exit"] = prepare.returncode
    if prepare.returncode != 0:
        result.update(status="FAILED", failure="prepare")
        write_json(attempt_dir / "result.json", result)
        return result
    deployment_path = work_root / "deployment.json"
    try:
        deployment = json.loads(deployment_path.read_text())
        deployment["storage"]["cache_root"] = str(shared_cache)
        write_json(deployment_path, deployment)
    except Exception as error:
        result.update(status="FAILED", failure=f"deployment-patch: {error}")
        write_json(attempt_dir / "result.json", result)
        return result
    result["deployment_id"] = deployment.get("deployment_id")
    result["configuration_sha256"] = hashlib.sha256(deployment_path.read_bytes()).hexdigest()
    result["topology_sha256"] = deployment.get("platform", {}).get("topology_sha256")
    result["catalog_digest"] = deployment.get("requester", {}).get("catalog", {}).get("content_digest")
    check = command([str(prefix / "bin/ndnsf-di"), "cluster", "check",
                     "--config", str(deployment_path)], timeout=300,
                    log=check_log, cwd=REPO)
    result["check_exit"] = check.returncode
    if check.returncode != 0:
        result.update(status="FAILED", failure="cluster-check")
        write_json(attempt_dir / "result.json", result)
        shutil.rmtree(work_root, ignore_errors=True)
        return result
    result["status"] = "RUNNING"
    upstream = command([str(prefix / "bin/ndnsf-di"), "cluster", "up",
                        "--config", str(deployment_path), "--timeout", "3600",
                        "--timing"], timeout=3700, log=up_log, cwd=REPO)
    result["cluster_up_exit"] = upstream.returncode
    state_candidates = sorted((work_root / "state").glob("*/state.json"))
    if not state_candidates:
        result.update(status="FAILED", failure="missing-state")
        shutil.rmtree(work_root, ignore_errors=True)
        write_json(attempt_dir / "result.json", result)
        return result
    state_path = state_candidates[-1]
    state = json.loads(state_path.read_text())
    result["state"] = {
        "status": state.get("status"),
        "execution": state.get("execution"),
        "failure": state.get("failure"),
        "failure_boundary": state.get("failure_boundary"),
        "wall_seconds": state.get("wall_seconds"),
        "diagnostic_logging": state.get("diagnostic_logging"),
        "requester": state.get("requester"),
        "cleanup": state.get("cleanup"),
        "facility_cleanup": state.get("facility", {}).get("cleanup"),
        "configuration_sha256": state.get("configuration_sha256"),
        "deployment_id": state.get("deployment_id"),
    }
    result["evidence"] = copy_attempt_evidence(work_root, attempt_dir, state)
    stats_file = attempt_dir / "requester-statistics.jsonl"
    result["turns"] = parse_requester_stats(stats_file)
    result["provider_statistics"] = {}
    for provider in ("provider-0", "provider-1"):
        path = attempt_dir / f"{provider}-statistics.jsonl"
        rows = []
        if path.is_file():
            for line in path.read_text(errors="replace").splitlines():
                if line.strip():
                    rows.append(json.loads(line))
        result["provider_statistics"][provider] = rows
    if state.get("execution") == "COMPLETE" and state.get("status") == "STOPPED":
        oracle = command([
            str(prefix / "bin/multiturn-oracle"),
            "--deployment-state", str(state_path),
            "--require-multi-token", "--model-reference",
        ], timeout=600, log=oracle_log, cwd=REPO)
        result["oracle_exit"] = oracle.returncode
        result["oracle_pass"] = oracle.returncode == 0
    else:
        result["oracle_exit"] = None
        result["oracle_pass"] = False
    cleanup = result.get("state", {}).get("cleanup") or []
    facility = result.get("state", {}).get("facility_cleanup") or []
    result["cleanup_ok"] = bool(cleanup) and all(
        not row.get("forced") and row.get("status") == "ZERO" for row in cleanup + facility
    )
    result["status"] = "COMPLETE" if (
        result.get("oracle_pass") and result.get("cluster_up_exit") == 0 and result["cleanup_ok"]
    ) else "FAILED"
    if result["status"] != "COMPLETE":
        reasons = []
        if result.get("cluster_up_exit") != 0:
            reasons.append("cluster-up-exit")
        if not result.get("oracle_pass"):
            reasons.append("oracle")
        if not result.get("cleanup_ok"):
            reasons.append("cleanup")
        result["failure"] = result.get("failure") or ",".join(reasons)
    write_json(attempt_dir / "result.json", result)
    shutil.rmtree(work_root, ignore_errors=True)
    return result


def run_cell(k: int, state_spec: tuple[int, str, str], *,
             profiles_root: Path, work_base: Path, results_root: Path,
             cache_base: Path, prefix: Path, asset_manifest: Path,
             model_cache: Path, source_cache_base: Path, phase: str,
             cache_mode: str, force: bool = False, ack_timeout_ms: int = 1000) -> dict:
    cell = cell_name(k, state_spec)
    final_path = results_root / phase / cell / "result.json"
    if final_path.is_file() and not force:
        try:
            old = json.loads(final_path.read_text())
            if old.get("status") in ("COMPLETE", "FAILED") and old.get("attempts"):
                return old
        except Exception:
            pass
    attempts = []
    for attempt in range(1, 3):
        result = run_attempt(
            k, state_spec, profiles_root=profiles_root, work_base=work_base,
            results_root=results_root, cache_base=cache_base, prefix=prefix,
            asset_manifest=asset_manifest, model_cache=model_cache,
            source_cache_base=source_cache_base, phase=phase, attempt=attempt,
            cache_mode=cache_mode, ack_timeout_ms=ack_timeout_ms)
        attempts.append(result)
        if result["status"] == "COMPLETE":
            break
        if state_spec == BASELINE:
            shutil.rmtree(cache_base / f"pp{k:02d}", ignore_errors=True)
    final = dict(attempts[-1])
    final["attempts"] = [{"attempt": row["attempt"], "status": row["status"],
                          "failure": row.get("failure")} for row in attempts]
    write_json(final_path, final)
    return final


def run_k(k: int, *, profiles_root: Path, work_base: Path, results_root: Path,
          cache_base: Path, prefix: Path, asset_manifest: Path,
          model_cache: Path, source_cache_base: Path, phase: str,
          states: list[tuple[int, str, str]], force: bool = False,
          ack_timeout_ms: int = 1000) -> list[dict]:
    cache_root = cache_base / f"pp{k:02d}"
    if phase == "t1":
        fresh = not (results_root / phase / cell_name(k, BASELINE) / "result.json").is_file()
        if fresh or force or not cache_root.is_dir():
            shutil.rmtree(cache_root, ignore_errors=True)
            cache_root.mkdir(parents=True, exist_ok=True)
            os.chmod(cache_root, 0o700)
    rows = []
    ordered = sorted(states, key=lambda item: (item != BASELINE, STATES.index(item)))
    for state_spec in ordered:
        mode = "cold-shared-cache" if phase == "t1" and state_spec == BASELINE else "warm-shared-cache"
        rows.append(run_cell(
            k, state_spec, profiles_root=profiles_root, work_base=work_base,
            results_root=results_root, cache_base=cache_base, prefix=prefix,
            asset_manifest=asset_manifest, model_cache=model_cache,
            source_cache_base=source_cache_base, phase=phase, cache_mode=mode,
            force=force, ack_timeout_ms=ack_timeout_ms))
    return rows


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--phase", choices=("t1", "t2"), required=True)
    parser.add_argument("--profiles-root", type=Path,
                        default=Path("/home/tma1/NDN/spec290-work/matrix-profiles"))
    parser.add_argument("--work-base", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/matrix"))
    parser.add_argument("--results-root", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/matrix-results"))
    parser.add_argument("--cache-base", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/shared-caches"))
    parser.add_argument("--prefix", type=Path, default=Path("/usr/local"))
    parser.add_argument("--asset-manifest", type=Path,
                        default=Path("/home/tma1/ndn-assets/qwen3-0.6b-int4-v1/asset-manifest.json"))
    parser.add_argument("--model-cache", type=Path,
                        default=Path("/home/tma1/.cache/ndnsf-di/models"))
    parser.add_argument("--source-cache-base", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec290-work/source-caches"))
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--ks", type=int, nargs="*", default=list(range(1, 28)))
    parser.add_argument("--states", choices=("all", "baseline"), default="all")
    parser.add_argument("--force", action="store_true")
    parser.add_argument("--ack-timeout-ms", type=int, default=5000,
                        help="ACK collection window passed to deployment preparation (default 5000)")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("run this matrix orchestrator as root")
    args.work_base.mkdir(parents=True, exist_ok=True)
    args.results_root.mkdir(parents=True, exist_ok=True)
    args.cache_base.mkdir(parents=True, exist_ok=True)
    args.source_cache_base.mkdir(parents=True, exist_ok=True)
    states = [BASELINE] if args.states == "baseline" else STATES
    if args.phase == "t2":
        # T2 is added after the T1 result set has been summarized.
        raise SystemExit("T2 selection is implemented by the follow-up T2 driver")
    def one(k: int) -> list[dict]:
        print(f"starting k={k} phase={args.phase}", flush=True)
        rows = run_k(k, profiles_root=args.profiles_root, work_base=args.work_base,
                     results_root=args.results_root, cache_base=args.cache_base,
                     prefix=args.prefix, asset_manifest=args.asset_manifest,
                     model_cache=args.model_cache, source_cache_base=args.source_cache_base,
                     phase=args.phase, states=states, force=args.force,
                     ack_timeout_ms=args.ack_timeout_ms)
        print(f"finished k={k} phase={args.phase}: "
              + ", ".join(f"{r['cell']}={r['status']}" for r in rows), flush=True)
        return rows
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as pool:
        futures = {pool.submit(one, k): k for k in args.ks}
        for future in concurrent.futures.as_completed(futures):
            k = futures[future]
            try:
                for row in future.result():
                    if row["status"] != "COMPLETE":
                        failures.append(row["cell"])
            except Exception as error:
                print(f"worker k={k} raised: {error}", file=sys.stderr, flush=True)
                failures.append(f"k{k}")
    print(f"phase={args.phase} failures={len(failures)}: {failures}", flush=True)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
