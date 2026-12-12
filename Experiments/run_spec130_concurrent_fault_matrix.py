#!/usr/bin/env python3
"""Legacy conflict-comparison analysis/runner; requires explicit historical inputs.

The original v2 campaign manifest is not distributed. Parser fixtures are
synthetic and cannot be used to execute or qualify a campaign.
"""

from __future__ import annotations

import argparse
import csv
from datetime import datetime, timezone
import fcntl
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from typing import Any, Iterable


ROOT = Path(__file__).resolve().parents[1]
LAUNCHER = ROOT / "Experiments/NDNSF_DI_ConcurrentFaultBoundaries_Minindn.py"
SPEC129_RUNNER_NAME = "run_spec129_selection_gated_deployment_matrix.py"
FROZEN_SOURCES = tuple(ROOT / name for name in (
    "NDNSF-DistributedInference/ndnsf_distributed_inference/core/conflict_coordination.py",
    "NDNSF-DistributedInference/ndnsf_distributed_inference/core/deployment_control.py",
    "NDNSF-DistributedInference/ndnsf_distributed_inference/deployment.py",
    "Experiments/NDNSF_DI_ConcurrentFaultBoundaries_Minindn.py",
    "Experiments/run_spec130_concurrent_fault_matrix.py",
))

METRIC_SCHEMA = (
    "requestCount", "positiveAckCount", "negativeAckCount",
    "reservationCreatedCount", "reservationCommittedCount",
    "admissionGrantCount", "activationCount", "releaseCount", "expiryCount",
    "retryCount", "timeoutCount", "nackCount", "rejectionCount",
    "payloadDataCount", "mappingDataCount", "newMappingDataCount",
    "returnedNewMappingRatio", "payloadBytes", "mappingBytes",
    "safetyViolationCount", "orphanBeyondBoundCount", "staleRejectCount",
    "replayRejectCount", "tamperRejectCount", "splitBrainRejectCount",
    "completionCount", "boundedTerminationCount", "unavailableCount",
    "concurrentProgressCount", "falseSerializationCount", "blockingTimeMs",
    "completionLatencyMs", "p50LatencyMs", "p95LatencyMs",
    "eventCount", "packetPlaintextMatches",
)


def utc_now() -> str:
    return datetime.now(timezone.utc).isoformat()


def load_manifest(path: Path) -> dict[str, Any]:
    return json.loads(path.read_text(encoding="utf-8"))


def frozen_cells(manifest: dict[str, Any]) -> list[dict[str, Any]]:
    source = manifest
    values = [dict(value) for value in source["cells"]]
    next_cell = len(values) + 1
    statistics = source["statistics"]
    for seed in statistics["seeds"]:
        pair = f"S{int(seed)}"
        for mode in statistics["designs"]:
            values.append({
                "cell": next_cell, "pair": pair,
                "id": f"cycle-seed-{int(seed)}-{mode}",
                "graph": statistics["graph"], "mode": mode,
                "fault": statistics["fault"], "seed": int(seed),
                "expectedAvailability": "measured",
            })
            next_cell += 1
    return values


def validate_manifest(manifest: dict[str, Any]) -> None:
    cells = frozen_cells(manifest)
    if manifest.get("schemaVersion") != "spec130-confirmation-v2":
        raise RuntimeError("unsupported Spec 130 manifest schema")
    expected_count = int(manifest.get("expectedExpandedCellCount", 0))
    if [value.get("cell") for value in cells] != list(range(1, expected_count + 1)):
        raise RuntimeError("Spec 130 manifest expanded cell order is invalid")
    if len({value.get("id") for value in cells}) != expected_count:
        raise RuntimeError("Spec 130 manifest contains duplicate cell IDs")
    if manifest.get("automaticRetry") or manifest.get("rerunAllowed"):
        raise RuntimeError("formal Spec 130 cells cannot retry or rerun automatically")
    if manifest.get("spec129Policy") != "hash-only-never-invoke":
        raise RuntimeError("Spec 129 boundary is not frozen")
    required_graphs = {"disjoint", "identical", "nested", "partial", "cycle"}
    if not required_graphs <= {value.get("graph") for value in cells}:
        raise RuntimeError("conflict graph coverage is incomplete")
    if {"centralized", "lease-only"} != {value.get("mode") for value in cells}:
        raise RuntimeError("coordination comparison coverage is incomplete")
    stats = manifest.get("statistics") or {}
    seeds = stats.get("seeds") or []
    if len(seeds) != 22 or len(set(seeds)) != len(seeds):
        raise RuntimeError("stochastic seed plan is not independently frozen")
    pairs: dict[str, set[str]] = {}
    for cell in cells:
        pairs.setdefault(str(cell.get("pair", "")), set()).add(cell["mode"])
    if not pairs or any(modes != {"centralized", "lease-only"}
                        for modes in pairs.values()):
        raise RuntimeError("every deterministic and stochastic case must be paired")
    serialized = json.dumps(manifest, sort_keys=True).lower()
    if any(token in serialized for token in ("run_spec129", "uav", "codec")):
        raise RuntimeError("manifest crosses a frozen or workload-specific boundary")


def digest_path(path: Path) -> str:
    try:
        return hashlib.sha256(path.read_bytes()).hexdigest()
    except PermissionError:
        completed = subprocess.run(["sudo", "-n", "sha256sum", "--", str(path)],
                                   text=True, capture_output=True, check=True)
        return completed.stdout.split()[0]


def hash_files(paths: Iterable[Path]) -> dict[str, str]:
    values = {}
    for path in paths:
        if not path.is_file():
            raise RuntimeError(f"missing frozen source: {path}")
        values[str(path.relative_to(ROOT))] = digest_path(path)
    return values


def hash_tree(path: Path, label: str) -> dict[str, str]:
    if not path.is_dir():
        raise RuntimeError(f"missing immutable tree: {path}")
    return {label + "/" + str(item.relative_to(path)): digest_path(item)
            for item in sorted(path.rglob("*")) if item.is_file()}


def hash_spec129_evidence(spec_root: Path, result_root: Path) -> dict[str, str]:
    values = hash_tree(spec_root, "prior-definition")
    values.update(hash_tree(result_root, "prior-evidence"))
    return values


def process_ancestry(pid: int | None = None) -> set[int]:
    current = os.getpid() if pid is None else int(pid)
    values = set()
    while current > 1 and current not in values:
        values.add(current)
        try:
            current = int(Path(f"/proc/{current}/stat").read_text(
                encoding="utf-8").split()[3])
        except (FileNotFoundError, IndexError, ValueError):
            break
    return values


def owner_processes(process_table: str,
                    ignored_pids: set[int] | None = None) -> list[str]:
    ignored = set(ignored_pids or ()) | {os.getpid()}
    tokens = (LAUNCHER.name, Path(__file__).name, "minindn")
    values = []
    for line in process_table.splitlines():
        fields = line.split(None, 1)
        if fields and fields[0].isdigit() and int(fields[0]) in ignored:
            continue
        if SPEC129_RUNNER_NAME in line:
            values.append(line)
        elif any(token in line for token in tokens):
            values.append(line)
    return values


def validate_live_invoker(euid: int | None = None) -> None:
    if (os.geteuid() if euid is None else euid) != 0:
        raise PermissionError("formal Spec 130 confirmation requires one root owner")


def build_identity() -> dict[str, Any]:
    revision = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT,
                              text=True, capture_output=True,
                              check=False).stdout.strip()
    library = ROOT / "build/libndn-service-framework.so"
    bindings = sorted((ROOT / "pythonWrapper/ndnsf").glob("_ndnsf*.so"))
    if not library.is_file() or not bindings:
        raise RuntimeError("full source and Python binding build must precede Spec 130")
    return {"gitRevision": revision,
            "gitDirty": bool(subprocess.run(
                ["git", "status", "--porcelain"], cwd=ROOT, text=True,
                capture_output=True, check=False).stdout),
            "python": sys.version,
            "librarySha256": digest_path(library),
            "bindingSha256": digest_path(bindings[0])}


def command_for(cell: dict[str, Any], output: Path, manifest_path: Path,
                manifest_digest: str) -> list[str]:
    return ["sudo", "-n", "-E", "timeout", "300s", sys.executable,
            str(LAUNCHER), "--scenario", cell["id"],
            "--graph", cell["graph"], "--mode", cell["mode"],
            "--fault", cell["fault"], "--experiment-manifest", str(manifest_path),
            "--manifest-digest", manifest_digest,
            "--seed", str(int(cell.get("seed", 0))), "--output", str(output)]


def expected_availability(cell: dict[str, Any], manifest: dict[str, Any]) -> str:
    del manifest
    return str(cell["expectedAvailability"])


def reservation_ledger_state(boot, events):
    active = {}
    seen = set()
    violations = 0
    for sequence, event in enumerate(events, 1):
        if event["sequence"] != sequence or event["provider_boot_epoch"] != boot:
            raise ValueError("Provider ledger has a gap or a wrong boot binding")
        kind = event["kind"]
        reservation = event["reservation_id"]
        if kind == "ACQUIRE":
            if not reservation or reservation in seen or event["units"] != 1:
                raise ValueError("invalid capacity-one reservation acquisition")
            seen.add(reservation)
            active[reservation] = (event["request_identity"], "TENTATIVE")
            violations += len(active) > 1
        elif kind in {"COMMIT", "RELEASE", "EXPIRE"}:
            if reservation not in active or active[reservation][0] != event["request_identity"]:
                raise ValueError("reservation transition lacks its matching acquisition")
            if kind == "COMMIT":
                if active[reservation][1] != "TENTATIVE":
                    raise ValueError("reservation was committed more than once")
                active[reservation] = (event["request_identity"], "COMMITTED")
            else:
                del active[reservation]
        else:
            raise ValueError("unknown Provider ledger event")
    return active, violations


def reservation_safety(providers, observations, expected_providers):
    """Read Provider capacity from event order and expiry from pre-shutdown state."""
    expected = set(expected_providers)
    if len(observations) != len(expected) or {item["provider"] for item in observations} != expected:
        raise ValueError("pre-shutdown Provider observations are incomplete")

    ledgers = {}
    for snapshot in [*providers, *observations]:
        identity = (snapshot["provider"], snapshot["bootEpoch"])
        events = snapshot["ledgerEvents"]
        if identity[0] not in expected or not identity[1] or not isinstance(events, list):
            raise ValueError("invalid Provider ledger identity")
        previous = ledgers.get(identity, [])
        short, long = sorted((previous, events), key=len)
        if short != long[:len(short)]:
            raise ValueError("inconsistent snapshots of one Provider boot")
        ledgers[identity] = long

    violations = sum(reservation_ledger_state(boot, events)[1]
                     for (_, boot), events in ledgers.items())
    orphans = 0
    for snapshot in observations:
        checked_at = snapshot["observedAtMs"]
        if checked_at <= 0 or snapshot["reason"] == "STOPPED":
            raise ValueError("expiry evidence was captured after shutdown")
        if not 0 < snapshot["leaseHorizonMs"] <= checked_at <= snapshot["collectedAtMs"]:
            raise ValueError("Provider snapshot does not cover the declared lease horizon")
        active, _ = reservation_ledger_state(snapshot["bootEpoch"], snapshot["ledgerEvents"])
        reservations = snapshot["reservations"]
        if not isinstance(reservations, list):
            raise ValueError("Provider reservation snapshot is not a list")
        for item in reservations:
            state = item["state"]
            if state == "RELEASED":
                continue
            if state == "TENTATIVE":
                deadline = item["tentative_expires_at_ms"]
            elif state == "COMMITTED":
                deadline = item["committed_expires_at_ms"]
            else:
                raise ValueError("invalid state in Provider capacity snapshot")
            if deadline <= 0:
                raise ValueError("live reservation lacks a deadline")
            binding = active.pop(item["reservation_id"], None)
            if binding != ([item["requester"], item["request_id"], item["attempt"]], state):
                raise ValueError("live reservation disagrees with its ledger")
            orphans += checked_at >= deadline
        if active:
            raise ValueError("live reservations are missing from the Provider snapshot")
    return violations, orphans


def stale_reject_count(providers):
    """Count distinct old permits rejected at a new boot, ignoring repeated snapshots."""
    return len({(item["provider"], item["bootEpoch"], event["requestId"], event["permitId"])
                for item in providers for event in item.get("staleRejections", [])
                if event["previousBoot"] != item["bootEpoch"] and
                event["requestId"] and event["permitId"]})


def analyze_cell(cell: dict[str, Any], raw: dict[str, Any], return_code: int,
                 manifest: dict[str, Any], *, manifest_digest: str) -> dict[str, Any]:
    metrics = dict(raw.get("metrics") or {})
    missing = sorted(set(METRIC_SCHEMA) - set(metrics))
    mapping_count = int(metrics.get("mappingDataCount", 0))
    ratio = (int(metrics.get("newMappingDataCount", 0)) / mapping_count
             if mapping_count else 0.0)
    ratio_matches = abs(float(metrics.get("returnedNewMappingRatio", -1)) - ratio) < 1e-9
    availability = "unavailable" if int(metrics.get("unavailableCount", 0)) else "available"
    stochastic = cell["fault"] == "seeded-contention"
    stale = None
    try:
        stale = stale_reject_count(raw["providers"])
        safety = reservation_safety(raw["providers"], raw["providerObservations"],
                                    (f"/spec130/provider/{value}" for value in "ABC"))
    except (KeyError, TypeError, ValueError):
        safety = None
    checks = dict(raw.get("checks") or {})
    checks.update({
        "launcherExitZero": return_code == 0,
        "scenarioMatches": raw.get("scenario") == cell["id"],
        "manifestBound": raw.get("manifestDigest") == manifest_digest,
        "metricSchemaComplete": not missing,
        "staleEvidenceMatches": stale is not None and stale == metrics.get("staleRejectCount")
            and (cell["fault"] != "provider-restart" or cell["mode"] != "centralized" or stale > 0),
        "requesterHarnessHealthy": not any(item.get("harnessError")
                                          for item in raw.get("requesters", [])),
        "reservationEvidenceMatches": safety is not None and safety == (
            metrics.get("safetyViolationCount"), metrics.get("orphanBeyondBoundCount")),
        "singleInvocation": int(raw.get("invocationCount", 0)) == 1,
        "zeroSafetyViolation": int(metrics.get("safetyViolationCount", -1)) == 0,
        "zeroOrphanBeyondBound": int(metrics.get("orphanBeyondBoundCount", -1)) == 0,
        "zeroProtectedPlaintext": int(metrics.get("packetPlaintextMatches", -1)) == 0,
        "newMappingRatioValid": ratio_matches,
        "availabilityClassMatches": (stochastic or availability ==
                                      expected_availability(cell, manifest)),
    })
    accepted = bool(raw.get("passed")) and all(checks.values())
    return {**cell, **metrics, "availabilityOutcome": availability,
            "missingMetrics": missing, "checks": checks,
            "returnCode": return_code, "accepted": accepted,
            "terminalReason": raw.get("terminalReason", "")}


def write_csv(path: Path, rows: list[dict[str, Any]]) -> None:
    keys = ["cell", "id", "graph", "mode", "fault", "accepted",
            "availabilityOutcome", "returnCode", "terminalReason", *METRIC_SCHEMA]
    with path.open("w", encoding="utf-8", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=keys, extrasaction="ignore")
        writer.writeheader(); writer.writerows(rows)


def write_analysis(path: Path, rows: list[dict[str, Any]]) -> None:
    total_mapping = sum(int(row["mappingDataCount"]) for row in rows)
    total_new = sum(int(row["newMappingDataCount"]) for row in rows)
    value = {
        "payload": {"dataCount": sum(int(row["payloadDataCount"]) for row in rows),
                    "bytes": sum(int(row["payloadBytes"]) for row in rows)},
        "mapping": {"dataCount": total_mapping,
                    "bytes": sum(int(row["mappingBytes"]) for row in rows),
                    "newInformationCount": total_new,
                    "returnedNewInformationRatio": total_new / total_mapping
                    if total_mapping else 0.0},
        "retryCount": sum(int(row["retryCount"]) for row in rows),
        "timeoutCount": sum(int(row["timeoutCount"]) for row in rows),
        "nackCount": sum(int(row["nackCount"]) for row in rows),
        "rejectionCount": sum(int(row["rejectionCount"]) for row in rows),
        "safetyViolationCount": sum(int(row["safetyViolationCount"]) for row in rows),
        "unavailableCellCount": sum(row["availabilityOutcome"] == "unavailable"
                                    for row in rows),
        "centralized": [row for row in rows if row["mode"] == "centralized"],
        "leaseOnly": [row for row in rows if row["mode"] == "lease-only"],
    }
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n",
                    encoding="utf-8")


def run_native_toy(argv) -> int:
    parser = argparse.ArgumentParser(description="Compare native admission modes on local toy inputs.")
    parser.add_argument("--prefix", type=Path, required=True)
    parser.add_argument("--output-root", type=Path, required=True)
    args = parser.parse_args(argv)
    if os.geteuid() != 0:
        parser.error("MiniNDN requires root")
    os.umask(0o077)
    prefix = args.prefix.resolve(strict=True)
    output = args.output_root.resolve()
    output.mkdir()
    summary = {"schema": "ndnsf-di-native-admission-toy-v1", "status": "UNQUALIFIED", "cases": []}
    try:
        for relationship in ("shared-resource", "disjoint-resources", "provider-restart"):
            matched = None
            for mode in ("lease-only", "centralized"):
                run = output / f"{relationship}-{mode}"
                row = {"relationship": relationship, "mode": mode, "evidence": str(run)}
                summary["cases"].append(row)
                command = [sys.executable, str(LAUNCHER), "native-pair", "--prefix", str(prefix),
                           "--output-dir", str(run), "--mode", mode, "--relationship", relationship]
                row["command"] = command
                with (output / (run.name + ".log")).open("w") as log:
                    row["exit"] = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT,
                                                 timeout=150, check=False).returncode
                if row["exit"]:
                    raise RuntimeError(f"native admission case failed: {run.name}")
                receipt = load_manifest(run / "result.json")
                if (receipt["status"], receipt["mode"], receipt["relationship"]) != (
                        "PASS", mode, relationship):
                    raise RuntimeError(f"native admission receipt does not match {run.name}")
                identity = {key: receipt[key] for key in ("artifacts", "inputs", "references",
                                                         "sources", "fixture", "topology")}
                if matched is not None and identity != matched:
                    raise RuntimeError(f"native admission inputs differ within {relationship}")
                matched = identity
                row["beforeHolderRelease"] = receipt["beforeHolderRelease"]
                row["requests"] = receipt["requests"]
                if relationship == "provider-restart":
                    row["restart"] = receipt["restart"]
                row["cleanupCount"] = len(receipt["cleanup"])
        summary["status"] = "PASS"
    finally:
        (output / "campaign-summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(f"SPEC236_NATIVE_ADMISSION_TOY_OK evidence={output}")
    return 0


def main() -> int:
    if sys.argv[1:2] == ["native-toy"]:
        return run_native_toy(sys.argv[2:])
    parser = argparse.ArgumentParser()
    parser.add_argument("--manifest", type=Path, required=True,
                        help="explicit original v2 campaign manifest; synthetic fixtures are rejected")
    parser.add_argument("--prior-spec-root", type=Path, required=True,
                        help="explicit frozen prior definition directory, hashed only")
    parser.add_argument("--prior-evidence-root", type=Path, required=True,
                        help="explicit frozen prior evidence directory, hashed only")
    parser.add_argument("--output-root", required=True)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--require-minindn", action="store_true")
    args = parser.parse_args()
    output = Path(args.output_root).resolve()
    if any(value in output.name.lower() for value in ("spec129", "spec128")):
        raise RuntimeError("frozen prior-Spec namespace cannot be a destination")
    if output.exists():
        raise RuntimeError("output reuse is forbidden for exact-once Spec 130 confirmation")
    manifest_path = args.manifest.resolve()
    manifest_source = load_manifest(manifest_path); validate_manifest(manifest_source)
    if manifest_source.get("synthetic"):
        raise RuntimeError("SYNTHETIC_MANIFEST_NOT_EXECUTABLE")
    manifest_digest = digest_path(manifest_path)
    source_hashes = hash_files(FROZEN_SOURCES)
    spec129_before = hash_spec129_evidence(args.prior_spec_root, args.prior_evidence_root)
    identity = build_identity()
    output.mkdir(parents=True)
    lock_file = (output / ".campaign.lock").open("x+")
    fcntl.flock(lock_file.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    manifest = []
    for cell in frozen_cells(manifest_source):
        cell_output = output / f"cell-{cell['cell']:02d}-{cell['id']}"
        manifest.append({"cell": cell, "outputPath": str(cell_output),
                         "command": command_for(cell, cell_output, manifest_path, manifest_digest),
                         "invocationCount": 0})
    (output / "campaign-manifest.json").write_text(
        json.dumps({"manifestDigest": manifest_digest, "entries": manifest},
                   indent=2, sort_keys=True) + "\n", encoding="utf-8")
    if args.dry_run:
        summary = {"status": "DRY_RUN", "createdAt": utc_now(),
                   "cellCount": len(manifest), "manifestDigest": manifest_digest,
                   "sourceHashes": source_hashes,
                   "spec129HashesBefore": spec129_before,
                   "buildIdentity": identity}
        (output / "campaign-summary.json").write_text(
            json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        return 0
    if not args.require_minindn:
        raise RuntimeError("live Spec 130 confirmation requires --require-minindn")
    validate_live_invoker()
    process_table = subprocess.run(
        ["ps", "-eo", "pid=,ppid=,stat=,etimes=,user=,args="], text=True,
        capture_output=True, check=True).stdout
    owners = owner_processes(process_table, process_ancestry())
    if owners:
        raise RuntimeError("another campaign owner exists: " + owners[0])
    rows = []
    for entry in manifest:
        if entry["invocationCount"] != 0:
            raise RuntimeError("cell invocation count is not zero before launch")
        cell_output = Path(entry["outputPath"]); cell_output.mkdir()
        entry["invocationCount"] = 1
        (output / "campaign-manifest.json").write_text(
            json.dumps({"manifestDigest": manifest_digest, "entries": manifest},
                       indent=2, sort_keys=True) + "\n", encoding="utf-8")
        completed = subprocess.run(entry["command"], cwd=ROOT, text=True,
                                   capture_output=True)
        (cell_output / "runner.stdout.log").write_text(completed.stdout, encoding="utf-8")
        (cell_output / "runner.stderr.log").write_text(completed.stderr, encoding="utf-8")
        summary_path = cell_output / "cell-summary.json"
        raw = json.loads(summary_path.read_text(encoding="utf-8")) if summary_path.is_file() else {}
        rows.append(analyze_cell(entry["cell"], raw, completed.returncode,
                                 manifest_source, manifest_digest=manifest_digest))
    spec129_after = hash_spec129_evidence(args.prior_spec_root, args.prior_evidence_root)
    unchanged = spec129_before == spec129_after
    write_csv(output / "campaign-runs.csv", rows)
    write_csv(output / "campaign-cells.csv", rows)
    write_analysis(output / "campaign-analysis.json", rows)
    summary = {"status": "PASS" if all(row["accepted"] for row in rows)
               and unchanged else "FAIL", "completedAt": utc_now(),
               "cellCount": len(manifest),
               "acceptedCount": sum(bool(row["accepted"]) for row in rows),
               "failedCount": sum(not bool(row["accepted"]) for row in rows),
               "manifestDigest": manifest_digest, "sourceHashes": source_hashes,
               "spec129HashesBefore": spec129_before,
               "spec129HashesAfter": spec129_after, "spec129Unchanged": unchanged,
               "buildIdentity": identity, "cells": rows}
    (output / "campaign-summary.json").write_text(
        json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return 0 if summary["status"] == "PASS" else 1


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:  # noqa: BLE001
        print(f"SPEC130_RUNNER_ERROR: {error}", file=sys.stderr)
        raise SystemExit(2)
