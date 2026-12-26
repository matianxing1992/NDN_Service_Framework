#!/usr/bin/env python3
"""Summarize Spec 294 T007 installed-training evidence from one or more work roots.

Reads only files the installed MiniNDN launcher and the installed Provider wrote
under `<work-root>/evidence/`; it never launches actors or changes run state:

  record.json                    deployment, phases, checks, cleanup receipt
  probe-prepare.log              SHARD_ROLE rows (rows per role), mode, layout
  probe-verify.log               REPORT line, request lifecycle timestamps
  provider-*.log                 NDNSF_DI_WORKER_USAGE, runner reuse, cache
  provider-statistics-*.jsonl    per-request wall/CPU and network transfers

For each work root it reports: candidate identity (prefix and binary digests),
effective sample count, samples/second, per-end wall and process CPU, worker
peak RSS, publication/receive logical object counts and data wire bytes, the
per-version logical publication table predicted by the C4 contract, and the
available phase split from the probe/Provider logs.  Timing that the production
path does not instrument (per-step forward/backward/update/save) is reported
explicitly as null instead of being invented.

Usage:
  summarize-spec294-accounting.py WORK_ROOT [WORK_ROOT ...]
      [--json-out PATH] [--no-table] [--candidate COMMIT]

The script only needs read access to the work roots; run it with the same user
that may read them (`sudo -n` for `/var/lib/ndnsf-experiments`).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path


def sha256_file(path: Path) -> str | None:
    try:
        digest = hashlib.sha256()
        with path.open("rb") as stream:
            for chunk in iter(lambda: stream.read(1 << 20), b""):
                digest.update(chunk)
        return "sha256:" + digest.hexdigest()
    except OSError:
        return None


def read_json(path: Path) -> dict | None:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def read_text(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""


TS_RE = re.compile(r"^(\d+(?:\.\d+)?)\s")


def timestamped_lines(text: str) -> list[tuple[float, str]]:
    points = []
    for line in text.splitlines():
        match = TS_RE.match(line)
        if match:
            points.append((float(match.group(1)), line))
    return points


def first_ts(points: list[tuple[float, str]], marker: str) -> float | None:
    for ts, line in points:
        if marker in line:
            return ts
    return None


def parse_prepare(text: str) -> dict:
    shards = []
    layout_steps = None
    replicas = None
    mode = None
    rounds = None
    single_shard = None
    for line in text.splitlines():
        if line.startswith("SHARD "):
            fields = dict(part.split("=", 1) for part in line.split()[1:] if "=" in part)
            single_shard = {
                "id": fields.get("id"),
                "version": fields.get("version"),
                "rows": int(fields.get("rows", 0)),
                "digest": fields.get("digest"),
            }
        elif line.startswith("SHARD_ROLE "):
            fields = dict(part.split("=", 1) for part in line.split()[1:] if "=" in part)
            shards.append({
                "role": int(fields["role"]),
                "id": fields["id"],
                "version": fields["version"],
                "rows": int(fields["rows"]),
                "digest": fields["digest"],
            })
        elif line.startswith("LAYOUT_STEPS "):
            layout_steps = int(line.split()[1])
        elif line.startswith("REPLICAS "):
            replicas = int(line.split()[1])
        elif line.startswith("MODE "):
            mode = line.split()[1]
        elif line.startswith("LAYOUT_ROUNDS "):
            rounds = int(line.split()[1])
    shards.sort(key=lambda item: item["role"])
    if not shards and single_shard is not None:
        shards.append({"role": 0, **single_shard})
    return {
        "shards": shards,
        "layout_steps": layout_steps,
        "replicas": replicas,
        "mode": mode,
        "layout_rounds": rounds,
    }


def parse_verify(text: str) -> dict:
    checks = []
    report = None
    for line in text.splitlines():
        if line.startswith("CHECK "):
            tokens = line.split()
            name = tokens[1]
            passed = len(tokens) > 2 and tokens[2] == "PASS"
            boundary = ""
            if not passed and "boundary=" in line:
                boundary = line.split("boundary=", 1)[1]
            checks.append({"name": name, "passed": passed, "boundary": boundary})
        elif line.startswith("REPORT "):
            fields = dict(part.split("=", 1) for part in line.split()[1:] if "=" in part)
            report = {
                "total": int(fields.get("total", 0)),
                "passed": int(fields.get("passed", 0)),
                "failed": int(fields.get("failed", 0)),
                "first_failure": fields.get("first_failure", ""),
            }
    scenario = None
    failure = None
    notes = []
    cancellation = None
    cancellation_receipts = []
    first_rejections = []
    for line in text.splitlines():
        if line.startswith("SCENARIO "):
            scenario = line[len("SCENARIO "):].strip()
        elif line.startswith("FAILURE "):
            fields = dict(part.split("=", 1) for part in line.split()[1:] if "=" in part)
            failure = {
                "code": fields.get("code"),
                "domain": fields.get("domain"),
                "boundary": fields.get("boundary"),
                "requestId": fields.get("requestId"),
                "raw": line[len("FAILURE "):].strip(),
            }
        elif line.startswith("NOTE "):
            note = line[len("NOTE "):]
            notes.append(note)
            if note.startswith("scenario=") and scenario is None:
                scenario = note.split()[0].split("=", 1)[1]
            # probe NOTE: "failure code=... domain=... boundary=... what=..."
            if note.startswith("failure code=") and failure is None:
                fields = dict(part.split("=", 1) for part in note.split()[1:] if "=" in part)
                failure = {
                    "code": fields.get("code"),
                    "domain": fields.get("domain"),
                    "boundary": fields.get("boundary"),
                    "what": " ".join(note.split("what=", 1)[1].split()) if "what=" in note else None,
                    "raw": note,
                }
        if "NDNSF_DI_NATIVE_CANCELLATION_RECEIPT" in line:
            fields = dict(part.split("=", 1) for part in line.split() if "=" in part)
            receipt = {
                "requestId": fields.get("requestId"),
                "expected": int(fields.get("expected", 0)),
                "fenced": int(fields.get("fenced", 0)),
                "drained": int(fields.get("drained", 0)),
            }
            cancellation_receipts.append(receipt)
            cancellation = receipt
        if ("NDNSF_DI_PLACEMENT_CANDIDATE_REJECTED" in line or
                "NDNSF_DI_TRAINING_CANDIDATE_REJECTED" in line or
                "NDNSF_DI_NATIVE_PROVIDER_TRAINING_NOT_AUTHORIZED" in line):
            match = re.search(r"reason=(.*)$", line)
            first_rejections.append({
                "marker": ("PLACEMENT_CANDIDATE_REJECTED"
                           if "PLACEMENT_CANDIDATE_REJECTED" in line else
                           "TRAINING_CANDIDATE_REJECTED"
                           if "TRAINING_CANDIDATE_REJECTED" in line else
                           "TRAINING_NOT_AUTHORIZED"),
                "detail": (match.group(1).strip() if match else line.strip())[:400],
            })
    if failure is not None and cancellation is not None:
        failure["cancellationReceipt"] = cancellation
    points = timestamped_lines(text)
    marker = lambda name, after=None: first_ts(
        [(ts, line) for ts, line in points
         if (after is None or ts >= after)], name)
    core_timer = marker("NDNSF_DI_NATIVE_CORE_TIMER")
    ack_closed = marker("NDNSF_DI_NATIVE_ACK_CLOSED", core_timer)
    selection_committed = marker("NDNSF_DI_NATIVE_SELECTION_COMMITTED", core_timer)
    # The training terminal Response is the first user RESPONSE audit after the
    # Selection was committed; earlier audits belong to model preparation.
    response_audit = marker("NDNSF_PUBLICATION_AUDIT role=user type=RESPONSE",
                            selection_committed)
    lifecycle = {
        "first_log_ts": points[0][0] if points else None,
        "last_log_ts": points[-1][0] if points else None,
        "core_timer_ts": core_timer,
        "ack_closed_ts": ack_closed,
        "selection_committed_ts": selection_committed,
        "response_audit_ts": response_audit,
        "core_timeout_ts": marker("NDNSF_DI_NATIVE_CORE_TIMEOUT", core_timer),
        "cancellation_receipt_ts": marker("NDNSF_DI_NATIVE_CANCELLATION_RECEIPT"),
        "cancellation_requested_ts": marker("NDNSF_DI_NATIVE_CANCELLATION_REQUESTED"),
        "selection_accepted_ts": marker("NDNSF_DI_NATIVE_SELECTION_ACCEPTED", core_timer),
    }
    digests = {}
    for note in notes:
        for key, field in (("result-digest=", "resultDigest"),
                           ("parameter-digest=", "parameterDigest")):
            if note.startswith(key) and field not in digests:
                digests[field] = note[len(key):].strip()
    return {"checks": checks, "report": report, "lifecycle": lifecycle,
            "scenario": scenario, "failure": failure, "notes": notes,
            "digests": digests,
            "cancellationReceipt": cancellation,
            "cancellationReceipts": cancellation_receipts,
            "firstRejections": first_rejections}


def lifecycle_deltas(lifecycle: dict) -> dict:
    def delta(left: str, right: str) -> float | None:
        a = lifecycle.get(left)
        b = lifecycle.get(right)
        if a is None or b is None:
            return None
        return round((b - a) * 1000.0, 3)

    return {
        "ack_and_selection_ms": delta("core_timer_ts", "selection_committed_ts"),
        "submit_to_ack_closed_ms": delta("core_timer_ts", "ack_closed_ts"),
        "ack_closed_to_selection_committed_ms": delta("ack_closed_ts", "selection_committed_ts"),
        "selection_committed_to_response_ms": delta("selection_committed_ts",
                                                    "response_audit_ts"),
        "request_begin_to_response_ms": delta("core_timer_ts", "response_audit_ts"),
        "first_to_last_log_ms": delta("first_log_ts", "last_log_ts"),
    }


ROUND_VERIFY_RE = re.compile(r"^probe-verify-(\d+)\.log$")
ROUND_EVALUATE_RE = re.compile(r"^probe-evaluate-(\d+)\.log$")


def discover_rounds(evidence: Path) -> list[dict]:
    """Per-round verify/evaluate evidence written by --verify-repeat.

    The single-round layout keeps the historical `probe-verify.log` and
    `probe-evaluate.log` names.  A repeated run writes one numbered pair per
    round; round 1 is the cold round and every later round is warm.
    """
    rounds: dict[int, dict] = {}
    for path in sorted(evidence.glob("probe-verify-*.log")):
        match = ROUND_VERIFY_RE.match(path.name)
        if match:
            rounds.setdefault(int(match.group(1)), {})["verify"] = path
    for path in sorted(evidence.glob("probe-evaluate-*.log")):
        match = ROUND_EVALUATE_RE.match(path.name)
        if match:
            rounds.setdefault(int(match.group(1)), {})["evaluate"] = path
    return [{"round": index, **rounds[index]} for index in sorted(rounds)]


def parse_evaluate(text: str) -> dict | None:
    checks = []
    report = None
    notes = []
    for line in text.splitlines():
        if line.startswith("CHECK "):
            tokens = line.split()
            passed = len(tokens) > 2 and tokens[2] == "PASS"
            boundary = line.split("boundary=", 1)[1] if (not passed and "boundary=" in line) else ""
            checks.append({"name": tokens[1], "passed": passed, "boundary": boundary})
        elif line.startswith("REPORT "):
            fields = dict(part.split("=", 1) for part in line.split()[1:] if "=" in part)
            report = {
                "total": int(fields.get("total", 0)),
                "passed": int(fields.get("passed", 0)),
                "failed": int(fields.get("failed", 0)),
                "first_failure": fields.get("first_failure", ""),
            }
        elif line.startswith("NOTE "):
            notes.append(line[len("NOTE "):])
    if report is None and not checks:
        return None
    return {"checks": checks, "report": report, "notes": notes}


def parse_provider_log(text: str) -> dict:
    workers = []
    parent_peaks = []
    reuse = {"lookup": 0, "lookup_hit": 0, "lookup_miss": 0, "bind_publisher": 0,
             "reuse_published": 0}
    onnx = []
    source_fetches = []
    for line in text.splitlines():
        marker = line.find("NDNSF_DI_WORKER_USAGE ")
        if marker >= 0:
            try:
                row = json.loads(line[marker + len("NDNSF_DI_WORKER_USAGE "):])
            except ValueError:
                row = None
            if isinstance(row, dict):
                workers.append({
                    "pid": row.get("pid"),
                    "wallNs": (row.get("reapedSteadyNs", 0) -
                               row.get("startedSteadyNs", 0)),
                    "peakRssBytes": row.get("peakRssBytes"),
                    "userCpuNs": row.get("userCpuNs"),
                    "systemCpuNs": row.get("systemCpuNs"),
                    "parentPeakAtReapBytes": row.get("parentPeakAtReapBytes"),
                })
        marker = line.find("NDNSF_DI_WORKER_POST_EXEC_USAGE ")
        if marker >= 0:
            try:
                row = json.loads(line[marker + len("NDNSF_DI_WORKER_POST_EXEC_USAGE "):])
            except ValueError:
                row = None
            if isinstance(row, dict) and row.get("peakRssBytes") is not None:
                parent_peaks.append(row["peakRssBytes"])
        if "NDNSF_DI_RUNNER_REUSE action=lookup" in line:
            reuse["lookup"] += 1
            if "found=1" in line:
                reuse["lookup_hit"] += 1
            elif "found=0" in line:
                reuse["lookup_miss"] += 1
        elif "NDNSF_DI_RUNNER_REUSE action=bind-publisher" in line:
            reuse["bind_publisher"] += 1
        elif "NDNSF_DI_PROVIDER_PREPARATION phase=RUNNER_REUSE_PUBLISHED" in line:
            reuse["reuse_published"] += 1
        if "NDNSF_DI_ONNX_SESSION_LOAD" in line:
            fields = dict(part.split("=", 1) for part in line.split() if "=" in part)
            onnx.append({
                "role": fields.get("role"),
                "cacheHit": fields.get("cacheHit"),
                "loads": fields.get("loads"),
                "hits": fields.get("hits"),
                "loadMs": fields.get("loadMs"),
            })
        if "NDNSF_DI_FIXED_ROLE_SOURCE_FETCH" in line:
            fields = dict(part.split("=", 1) for part in line.split() if "=" in part)
            source_fetches.append({"role": fields.get("role"), "bytes": fields.get("bytes")})
    worker_cpu_ns = sum((item.get("userCpuNs") or 0) + (item.get("systemCpuNs") or 0)
                        for item in workers)
    worker_peak = [item["peakRssBytes"] for item in workers
                   if item.get("peakRssBytes") is not None]
    parent_peak = parent_peaks + [item["parentPeakAtReapBytes"] for item in workers
                                  if item.get("parentPeakAtReapBytes") is not None]
    return {
        "workerCount": len(workers),
        "workerWallMs": round(sum(item["wallNs"] for item in workers) / 1e6, 3),
        "workerCpuMs": round(worker_cpu_ns / 1e6, 3),
        "workerPeakRssBytesMax": max(worker_peak) if worker_peak else None,
        "workerPeakRssBytesSum": sum(worker_peak) if worker_peak else None,
        "parentPeakRssBytesMax": max(parent_peak) if parent_peak else None,
        "runnerReuse": reuse,
        "onnxSessionLoads": onnx,
        "fixedRoleSourceFetches": source_fetches,
    }


def c4_expectation(mode: str, replicas: int, steps: int, rounds: int) -> dict:
    """Logical publications and remote consumptions predicted by the C4 contract.

    DP: N roles x B buckets per step, each member's GRADIENT read by the other
    N-1 members (B=1 object bucket per training object in this fixture).
    FedAvg: (N-1) remote DELTA consumptions per round plus one shared candidate
    read by the N-1 non-coordinator roles; START/DECISION/ADVANCE fan out to
    those same N-1 roles.
    """
    n = replicas
    if n == 1:
        # A single-replica plan seals no edges: no contribution leaves the only
        # Provider, so there is nothing to publish or receive on the wire.
        return {
            "versions": steps if mode != "fedavg" else rounds,
            "coordinator_pub": 0,
            "member_pub": 0,
            "coordinator_recv": 0,
            "member_recv": 0,
            "total_pub": 0,
            "total_recv": 0,
            "remote_contributions": 0,
            "per_version": {"coordinator_pub": 0, "member_pub": 0,
                            "coordinator_recv": 0, "member_recv": 0},
        }
    if mode == "fedavg":
        versions = rounds
        coordinator_pub = 4 * versions
        member_pub = 3 * versions + 1
        coordinator_recv = 3 * (n - 1) * versions + (n - 1)
        member_recv = 4 * versions
        remote_delta = (n - 1) * versions
        return {
            "versions": versions,
            "coordinator_pub": coordinator_pub,
            "member_pub": member_pub,
            "coordinator_recv": coordinator_recv,
            "member_recv": member_recv,
            "total_pub": coordinator_pub + member_pub * (n - 1),
            "total_recv": coordinator_recv + member_recv * (n - 1),
            "remote_contributions": remote_delta,
            "per_version": {
                "coordinator_pub": 4,
                "member_pub": 3,
                "coordinator_recv": 3 * (n - 1),
                "member_recv": 4,
            },
        }
    versions = steps
    coordinator_pub = 4 * versions
    member_pub = 3 * versions + 1
    coordinator_recv = 3 * (n - 1) * versions + (n - 1)
    member_recv = (n + 2) * versions
    return {
        "versions": versions,
        "coordinator_pub": coordinator_pub,
        "member_pub": member_pub,
        "coordinator_recv": coordinator_recv,
        "member_recv": member_recv,
        "total_pub": coordinator_pub + member_pub * (n - 1),
        "total_recv": coordinator_recv + member_recv * (n - 1),
        "remote_contributions": n * (n - 1) * versions,
        "per_version": {
            "coordinator_pub": 4,
            "member_pub": 3,
            "coordinator_recv": 3 * (n - 1),
            "member_recv": n + 2,
        },
    }


def transfer_summary(transfers: list[dict]) -> dict:
    result = {"publication": {"objects": 0, "dataWireBytes": 0, "tensorBytes": 0},
              "receive": {"objects": 0, "dataWireBytes": 0, "tensorBytes": 0}}
    for item in transfers:
        bucket = result.get(item.get("kind"))
        if bucket is None:
            continue
        bucket["objects"] += int(item.get("objects", 0))
        bucket["dataWireBytes"] += int(item.get("dataWireBytes", {}).get("observedTotal", 0))
        bucket["tensorBytes"] += int(item.get("tensorBytes", {}).get("observedTotal", 0))
    return result


def provider_suffix(identity: str) -> str:
    """Map a Provider identity to the short statistics/log suffix used by the
    launcher: /example/hello/provider3 -> 3, /example/hello/provider -> 0."""
    match = re.search(r"provider(\d*)$", identity or "")
    if not match:
        return ""
    return match.group(1) if match.group(1) else "0"


def summarize_round_statistics(evidence: Path, round_entries: list[dict]) -> None:
    """Attach cumulative and per-round Provider request rows.

    The launcher snapshots each round's cumulative `provider-statistics-*.jsonl`
    under `evidence/round-<i>/`.  A request row belongs to the first round whose
    snapshot mentions its requestId; rows new in round i are that round's work.
    """
    seen: set[tuple[str, str]] = set()
    for entry in round_entries:
        directory = evidence / f"round-{entry['round']}"
        files = sorted(directory.glob("provider-statistics-*.jsonl"))
        if (directory / "provider-statistics.jsonl").is_file():
            files.append(directory / "provider-statistics.jsonl")
        requests = []
        for stats in files:
            label = stats.stem.replace("provider-statistics-", "").lstrip("-") or "0"
            for row in summarize_statistics(stats):
                key = (row.get("requestId") or "", str(row.get("role") or ""))
                row["statisticsFile"] = f"round-{entry['round']}/{stats.name}"
                row["providerLabel"] = label
                row["newInRound"] = key not in seen
                if row["newInRound"]:
                    seen.add(key)
                requests.append(row)
        entry["providerRequests"] = requests
        new_rows = [row for row in requests if row["newInRound"]]
        entry["newRequests"] = len(new_rows)
        entry["newRequestWallMs"] = round(sum(row["wallMs"] or 0 for row in new_rows), 3)
        entry["newRequestProcessCpuMs"] = round(sum(row["processCpuMs"] or 0 for row in new_rows), 3)
        entry["newPublicationObjects"] = sum(row["publication"]["objects"] for row in new_rows)
        entry["newReceiveObjects"] = sum(row["receive"]["objects"] for row in new_rows)


def summarize_statistics(path: Path) -> list[dict]:
    rows = []
    for line in read_text(path).splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            row = json.loads(line)
        except ValueError:
            continue
        if row.get("type") != "request":
            continue
        work = row.get("workStatistics") or {}
        counts = work.get("counts") or {}
        transfers = transfer_summary(work.get("networkTransfers") or [])
        started = row.get("startedSteadyNs")
        finished = row.get("finishedSteadyNs")
        cpu_start = row.get("startedProcessCpuNs")
        cpu_finish = row.get("finishedProcessCpuNs")
        rows.append({
            "role": row.get("role"),
            "provider": row.get("provider"),
            "requestId": row.get("requestId"),
            "attemptEpoch": row.get("attemptEpoch"),
            "wallMs": round((finished - started) / 1e6, 3)
                      if started is not None and finished is not None else None,
            "processCpuMs": round((cpu_finish - cpu_start) / 1e6, 3)
                            if cpu_start is not None and cpu_finish is not None else None,
            "publication": transfers["publication"],
            "receive": transfers["receive"],
            "interestsReceived": sum(int(item.get("interestCount", {}).get("observedTotal", 0))
                                     for item in (work.get("networkTransfers") or [])
                                     if item.get("kind") == "receive"),
            "failureReason": row.get("failureReason"),
            "stoppedByUpstream": row.get("stoppedByUpstream"),
            "cacheObservations": row.get("cacheObservations") or [],
            "fixedRoleCacheMisses": counts.get("fixedRole.cacheMisses", 0),
            "fixedRoleCacheHits": counts.get("fixedRole.cacheHits", 0),
            "fixedSourceFetchedObjects": counts.get("fixedSource.fetchedObjects", 0),
            "fixedSourceFetchedPlaintextBytes": counts.get("fixedSource.fetchedPlaintextBytes", 0),
            "artifactCacheMisses": counts.get("core.artifactRetrievedObjects", 0),
            "phases": work.get("phases") or {},
            "counts": counts,
        })
    return rows


def phase_ms(phases: dict, name: str, field: str = "exclusiveWallNs") -> float | None:
    entry = phases.get(name)
    if not isinstance(entry, dict) or entry.get(field) is None:
        return None
    return round(entry[field] / 1e6, 3)


def summarize_work_root(path: Path, candidate: str | None = None) -> dict:
    evidence = path / "evidence"
    record = read_json(evidence / "record.json") or {}
    prepare_text = read_text(evidence / "probe-prepare.log")
    verify_text = read_text(evidence / "probe-verify.log")
    prepare = parse_prepare(prepare_text)
    verify = parse_verify(verify_text)
    # A repeated run may keep only numbered round logs.  Fall back to the last
    # round for the top-level configuration and lifecycle summary, and do not
    # double-count that round when rendering the per-round list.
    round_discovery = discover_rounds(evidence)
    if not verify_text and round_discovery:
        last_verify = round_discovery[-1].get("verify")
        if last_verify is not None:
            verify_text = read_text(last_verify)
            verify = parse_verify(verify_text)
    mode = record.get("mode") or prepare.get("mode") or "sync-dp"
    replicas = int(record.get("providers") or prepare.get("replicas") or 1)
    steps = int(record.get("steps") or prepare.get("layout_steps") or 0)
    rounds = int(record.get("rounds") or prepare.get("layout_rounds") or 0)
    evaluate_text = read_text(evidence / "probe-evaluate.log")
    evaluate = parse_evaluate(evaluate_text) if evaluate_text else None
    round_entries = []
    for item in round_discovery:
        entry = {"round": item["round"], "warm": item["round"] > 1,
                 "verifyLog": item.get("verify").name if item.get("verify") else None,
                 "evaluateLog": item.get("evaluate").name if item.get("evaluate") else None}
        if item.get("verify"):
            parsed = parse_verify(read_text(item["verify"]))
            entry["verify"] = {
                "report": parsed["report"],
                "scenario": parsed["scenario"],
                "failure": parsed["failure"],
                "digests": parsed.get("digests") or {},
                "lifecycleMs": lifecycle_deltas(parsed["lifecycle"]),
                "failedChecks": [c for c in parsed["checks"] if not c["passed"]],
            }
        if item.get("evaluate"):
            parsed_eval = parse_evaluate(read_text(item["evaluate"]))
            entry["evaluate"] = {
                "report": (parsed_eval or {}).get("report"),
                "failedChecks": [c for c in (parsed_eval or {}).get("checks", []) if not c["passed"]],
            }
        round_entries.append(entry)
    if round_entries:
        summarize_round_statistics(evidence, round_entries)
    prefix = Path(record.get("prefix", "")) if record.get("prefix") else None
    binaries = {}
    if prefix is not None:
        binaries["di-training-probe"] = sha256_file(prefix / "libexec/ndnsf-tests/di-training-probe")
        binaries["di-native-provider"] = sha256_file(prefix / "bin/di-native-provider")
        binaries["App_ServiceController"] = sha256_file(prefix / "bin/App_ServiceController")
        binaries["DI_NativeArtifactAuthority"] = sha256_file(
            prefix / "bin/DI_NativeArtifactAuthority")

    effective_samples = sum(item["rows"] for item in prepare["shards"])
    verify_seconds = (record.get("phases", {}).get("verify", {}) or {}).get("seconds")
    if verify_seconds is None and round_entries:
        rounds_phase = record.get("phases", {}).get("rounds") or []
        if rounds_phase:
            first_round = rounds_phase[0] or {}
            verify_seconds = first_round.get("verify_seconds")
        if verify_seconds is None:
            verify_seconds = (round_entries[0].get("verify") or {}).get("seconds")
    worker_summary = {}
    provider_logs = sorted(evidence.glob("provider-*.log"))
    if (evidence / "provider.log").is_file():
        provider_logs.append(evidence / "provider.log")
    for log in provider_logs:
        suffix = log.stem[len("provider"):].lstrip("-")
        worker_summary[suffix if suffix else "0"] = parse_provider_log(read_text(log))
    requests = []
    stats_files = sorted(evidence.glob("provider-statistics-*.jsonl"))
    if (evidence / "provider-statistics.jsonl").is_file():
        stats_files.append(evidence / "provider-statistics.jsonl")
    for stats in stats_files:
        provider_label = stats.stem.replace("provider-statistics-", "").lstrip("-")
        if not provider_label:
            provider_label = "0"
        for row in summarize_statistics(stats):
            row["statisticsFile"] = stats.name
            row["providerLabel"] = provider_label
            requests.append(row)
    trainer_rows = [row for row in requests if str(row.get("role", "")).startswith("trainer-")]
    trainer_rows.sort(key=lambda item: str(item["role"]))
    for row in trainer_rows:
        identity = str(row.get("provider") or "")
        suffix = identity.rsplit("provider", 1)[-1] if "provider" in identity else ""
        row["providerIndex"] = suffix if suffix.isdigit() else "0"
    totals = {
        "publicationObjects": sum(row["publication"]["objects"] for row in trainer_rows),
        "publicationDataWireBytes": sum(row["publication"]["dataWireBytes"]
                                        for row in trainer_rows),
        "publicationTensorBytes": sum(row["publication"]["tensorBytes"]
                                      for row in trainer_rows),
        "receiveObjects": sum(row["receive"]["objects"] for row in trainer_rows),
        "receiveDataWireBytes": sum(row["receive"]["dataWireBytes"] for row in trainer_rows),
        "receiveTensorBytes": sum(row["receive"]["tensorBytes"] for row in trainer_rows),
        "requestWallMsSum": round(sum(row["wallMs"] or 0 for row in trainer_rows), 3),
        "processCpuMsSum": round(sum(row["processCpuMs"] or 0 for row in trainer_rows), 3),
        "workerCpuMsSum": round(sum(item["workerCpuMs"] for item in worker_summary.values()), 3),
        "workerPeakRssBytesMax": max(
            (item["workerPeakRssBytesMax"] or 0 for item in worker_summary.values()),
            default=0),
        "parentPeakRssBytesMax": max(
            (item["parentPeakRssBytesMax"] or 0 for item in worker_summary.values()),
            default=0),
    }
    scenario_name = verify.get("scenario") or record.get("scenario") or "normal"
    # C4 counts completed training objects; a failed or cancelled scenario stops
    # before any contribution is published, so it has no C4 expectation.
    expected = c4_expectation(mode, replicas, steps, rounds) if replicas and (
        steps or rounds) and scenario_name == "normal" else None
    round_count = len(round_entries) if round_entries else 1
    if expected is not None and round_count > 1:
        # The cumulative statistics cover every repeated round; scale the
        # single-request C4 prediction by the number of rounds.
        for key in ("coordinator_pub", "member_pub", "coordinator_recv",
                    "member_recv", "total_pub", "total_recv", "remote_contributions"):
            expected[key] *= round_count
        for key in expected["per_version"]:
            expected["per_version"][key] *= round_count
        expected["singleRequest"] = c4_expectation(mode, replicas, steps, rounds)
        expected["repeatedRounds"] = round_count
    if expected is not None and trainer_rows:
        coordinator_role = str(trainer_rows[0]["role"])
        expected_roles = {}
        for row in trainer_rows:
            role = str(row["role"])
            if role == coordinator_role:
                expected_roles[role] = {
                    "publication": expected["coordinator_pub"],
                    "receive": expected["coordinator_recv"],
                }
            else:
                expected_roles[role] = {
                    "publication": expected["member_pub"],
                    "receive": expected["member_recv"],
                }
        # A repeated run has one request row per role per round; the per-row
        # expected values belong to one request, so only the aggregated total
        # is compared across rounds.
        if round_count <= 1:
            for row in trainer_rows:
                want = expected_roles[str(row["role"])]
                row["c4Expected"] = want
                row["c4Matches"] = (row["publication"]["objects"] == want["publication"] and
                                    row["receive"]["objects"] == want["receive"])
        expected["observedTotalPub"] = totals["publicationObjects"]
        expected["observedTotalRecv"] = totals["receiveObjects"]
        expected["observedMatches"] = (
            totals["publicationObjects"] == expected["total_pub"] and
            totals["receiveObjects"] == expected["total_recv"])
    if expected is not None and round_entries:
        single = expected.get("singleRequest") or expected
        for entry in round_entries:
            rows = [row for row in (entry.get("providerRequests") or [])
                    if row.get("newInRound") and str(row.get("role", "")).startswith("trainer-")]
            rows.sort(key=lambda item: str(item["role"]))
            if not rows:
                continue
            coordinator_role = str(rows[0]["role"])
            per_round = {"pub": 0, "recv": 0, "expectedPub": 0, "expectedRecv": 0,
                         "match": True, "roles": {}}
            for row in rows:
                role = str(row["role"])
                if role == coordinator_role:
                    want_pub, want_recv = single["coordinator_pub"], single["coordinator_recv"]
                else:
                    want_pub, want_recv = single["member_pub"], single["member_recv"]
                got_pub, got_recv = row["publication"]["objects"], row["receive"]["objects"]
                per_round["pub"] += got_pub
                per_round["recv"] += got_recv
                per_round["expectedPub"] += want_pub
                per_round["expectedRecv"] += want_recv
                per_round["roles"][role] = {"pub": got_pub, "recv": got_recv,
                                            "expectedPub": want_pub,
                                            "expectedRecv": want_recv,
                                            "match": got_pub == want_pub and got_recv == want_recv}
                per_round["match"] = per_round["match"] and got_pub == want_pub and got_recv == want_recv
            entry["c4"] = per_round
    samples_per_second = None
    if effective_samples and verify_seconds:
        samples_per_second = round(effective_samples / verify_seconds, 3)
    # Best available phase split. Production stats do not instrument the
    # per-step training forward/backward/update/commit/save boundaries; those
    # stay inside provider-handler and are reported as absent rather than
    # estimated.
    phase_names = ["provider-handler", "provider-role-join", "fixed-source-fetch",
                   "fixed-source-decode", "dependency-prefetch-worker",
                   "tensor-output-publication", "tensor-manifest-readiness-wait"]
    phase_split = {}
    for row in trainer_rows:
        role = str(row["role"])
        phase_split[role] = {name: phase_ms(row["phases"], name) for name in phase_names}
    resources = record.get("resources") or {}
    provider_resources = {}
    for identity, sample in (resources.get("providers") or {}).items():
        provider_resources[provider_suffix(identity)] = sample
    result = {
        "workRoot": str(path),
        "candidate": candidate,
        "prefix": record.get("prefix"),
        "binaries": binaries,
        "configuration": {
            "mode": mode,
            "replicas": replicas,
            "steps": steps,
            "rounds": rounds,
            "placement": record.get("placement") or "dynamic",
            "dataset": record.get("dataset", "synthetic"),
            "topology": record.get("topology"),
            "topologySha256": record.get("topology_sha256"),
            "service": record.get("service"),
            "namespace": record.get("namespace"),
        },
        "verify": {
            "seconds": verify_seconds,
            "exit": (record.get("phases", {}).get("verify", {}) or {}).get("exit"),
            "report": verify["report"],
            "failedChecks": [item for item in verify["checks"] if not item["passed"]],
            "checkCount": len(verify["checks"]),
            "digests": verify.get("digests") or {},
        },
        "samples": {
            "effectiveSamples": effective_samples,
            "shards": prepare["shards"],
            "samplesPerSecond": samples_per_second,
            "verifySeconds": verify_seconds,
        },
        "evaluate": evaluate,
        "rounds": round_entries,
        "scenario": (verify.get("scenario") or record.get("scenario") or "normal"),
        "failure": verify.get("failure"),
        "cancellationReceipt": verify.get("cancellationReceipt"),
        "cancellationReceipts": verify.get("cancellationReceipts") or [],
        "firstRejections": verify.get("firstRejections") or [],
        "lifecycleMs": lifecycle_deltas(verify["lifecycle"]),
        "requests": trainer_rows,
        "allRequests": requests,
        "totals": totals,
        "c4": expected,
        "phaseSplitMs": phase_split,
        "workerUsage": worker_summary,
        "providerResources": provider_resources,
        "cleanup": {
            "leftoverProcesses": (record.get("cleanup", {}) or {}).get("leftover_processes"),
            "nfdProcesses": (record.get("cleanup", {}) or {}).get("nfd_processes"),
            "processExits": [{item.get("label"): item.get("exit")}
                             for item in (record.get("cleanup", {}) or {}).get("processes", [])],
            "removedSockets": (record.get("cleanup", {}) or {}).get("removed_sockets"),
            "workRootRemoved": (record.get("cleanup", {}) or {}).get("work_root_removed"),
        },
    }
    return result


def fmt(value, digits: int = 2) -> str:
    if value is None:
        return "n/a"
    if isinstance(value, float):
        return f"{value:.{digits}f}"
    return str(value)


def render_table(result: dict) -> str:
    lines = []
    cfg = result["configuration"]
    lines.append(f"## {result['workRoot']}")
    lines.append(f"- candidate={result.get('candidate') or 'unrecorded'} prefix={result['prefix']}")
    lines.append(f"- config: mode={cfg['mode']} replicas={cfg['replicas']} steps={cfg['steps']} "
                 f"rounds={cfg['rounds']} placement={cfg['placement']} dataset={cfg['dataset']}")
    report = result["verify"]["report"] or {}
    lines.append(f"- scenario={result.get('scenario') or 'normal'}")
    failure = result.get("failure")
    if failure:
        lines.append(f"- failure: code={failure.get('code')} domain={failure.get('domain')} "
                     f"boundary={failure.get('boundary')}")
        if failure.get("what"):
            lines.append(f"- failure detail: {failure['what']}")
        cancellation = failure.get("cancellationReceipt")
        if cancellation:
            lines.append(f"- cancellation receipt: expected={cancellation['expected']} "
                         f"fenced={cancellation['fenced']} drained={cancellation['drained']}")
    for receipt in result.get("cancellationReceipts") or []:
        lines.append(f"- cancellation receipt: requestId={receipt.get('requestId')} "
                     f"expected={receipt['expected']} fenced={receipt['fenced']} "
                     f"drained={receipt['drained']}")
    rejections = result.get("firstRejections") or []
    if rejections:
        # A successful plan may also log rejected candidate trials; only a
        # failed scenario's first rejection is the failure boundary.
        label = "first rejection" if failure else "candidate rejections"
        for rejection in rejections:
            lines.append(f"- {label} [{rejection['marker']}]: {rejection['detail']}")
    lines.append(f"- verify: seconds={fmt(result['verify']['seconds'], 3)} "
                 f"REPORT total={report.get('total')} passed={report.get('passed')} "
                 f"failed={report.get('failed')} first_failure={report.get('first_failure')}")
    samples = result["samples"]
    rows = " ".join(f"role{item['role']}={item['rows']}" for item in samples["shards"])
    lines.append(f"- effective samples={samples['effectiveSamples']} ({rows}); "
                 f"samples/sec={fmt(samples['samplesPerSecond'], 2)}")
    evaluate = result.get("evaluate")
    if evaluate and evaluate.get("report"):
        er = evaluate["report"]
        lines.append(f"- evaluate (separate process): REPORT total={er.get('total')} "
                     f"passed={er.get('passed')} failed={er.get('failed')} "
                     f"first_failure={er.get('first_failure')}")
    for entry in result.get("rounds") or []:
        verify_report = (entry.get("verify") or {}).get("report") or {}
        parts = [f"round={entry['round']} ({'warm' if entry['warm'] else 'cold'})"]
        if verify_report:
            parts.append(f"verify total={verify_report.get('total')} "
                         f"passed={verify_report.get('passed')} "
                         f"failed={verify_report.get('failed')}")
        evaluate_report = (entry.get("evaluate") or {}).get("report") or {}
        if evaluate_report:
            parts.append(f"evaluate total={evaluate_report.get('total')} "
                         f"passed={evaluate_report.get('passed')} "
                         f"failed={evaluate_report.get('failed')}")
        lifecycle = (entry.get("verify") or {}).get("lifecycleMs") or {}
        if lifecycle.get("request_begin_to_response_ms") is not None:
            parts.append(f"submit->response={fmt(lifecycle['request_begin_to_response_ms'])}ms")
        digests = (entry.get("verify") or {}).get("digests") or {}
        if digests.get("resultDigest"):
            parts.append("result-digest=" + digests["resultDigest"][:23])
        if digests.get("parameterDigest"):
            parts.append("parameter-digest=" + digests["parameterDigest"][:23])
        lines.append("- " + " ".join(parts))
    life = result["lifecycleMs"]
    lines.append("- probe lifecycle: submit->ACK_CLOSED="
                 f"{fmt(life['submit_to_ack_closed_ms'])}ms ACK_CLOSED->SELECTION_COMMITTED="
                 f"{fmt(life['ack_closed_to_selection_committed_ms'])}ms "
                 f"SELECTION_COMMITTED->response={fmt(life['selection_committed_to_response_ms'])}ms "
                 f"request_begin->response={fmt(life['request_begin_to_response_ms'])}ms")
    lines.append("")
    rounds = result.get("rounds") or []
    if rounds:
        for entry in rounds:
            c4_round = entry.get("c4")
            lines.append(f"Round {entry['round']} ({'cold' if entry['warm'] is False else 'warm'}):")
            lines.append("| role | wall ms | process CPU ms | pub obj/bytes | recv obj/bytes | "
                         "C4 pub/recv | C4 match | Provider VmHWM MiB | Provider CPU ticks |")
            lines.append("|---|---|---|---|---|---|---|---|---|")
            rows = [row for row in (entry.get("providerRequests") or [])
                    if row.get("newInRound") and str(row.get("role", "")).startswith("trainer-")]
            rows.sort(key=lambda item: str(item["role"]))
            worker = {}
            for identity, sample in (result.get("providerResources") or {}).items():
                worker[str(identity)] = sample
            for row in rows:
                role = str(row["role"])
                c4_roles = (c4_round or {}).get("roles") or {}
                got = c4_roles.get(role) or {}
                provider_key = ""
                match = re.search(r"provider(\d*)$", str(row.get("provider") or ""))
                if match:
                    provider_key = match.group(1) or "0"
                sampled = worker.get(provider_key) or {}
                lines.append(
                    f"| {role} | {fmt(row['wallMs'])} | {fmt(row['processCpuMs'])} | "
                    f"{row['publication']['objects']}/{row['publication']['dataWireBytes']} | "
                    f"{row['receive']['objects']}/{row['receive']['dataWireBytes']} | "
                    f"{fmt(got.get('expectedPub')) + '/' + fmt(got.get('expectedRecv')) if got else 'n/a'} | "
                    f"{fmt(got.get('match'))} | "
                    f"{fmt(((sampled.get('vmHwmBytes') or 0) / 1048576), 2)} | "
                    f"{fmt(sampled.get('cpuTicks'))} ticks |")
            if c4_round:
                lines.append(f"| round total | {fmt(entry.get('newRequestWallMs'))} | "
                             f"{fmt(entry.get('newRequestProcessCpuMs'))} | "
                             f"{c4_round['pub']} | {c4_round['recv']} | "
                             f"{c4_round['expectedPub']}/{c4_round['expectedRecv']} | "
                             f"{fmt(c4_round['match'])} | | |")
            lines.append("")
        lines.append("Cumulative across all rounds (Provider request statistics):")
    lines.append("| role | wall ms | process CPU ms | pub obj/bytes | recv obj/bytes | "
                 "C4 pub/recv | C4 match | worker peak RSS MiB | worker CPU ms |")
    lines.append("|---|---|---|---|---|---|---|---|---|")
    for row in result["requests"]:
        role = str(row["role"])
        worker = result["workerUsage"].get(str(row.get("providerIndex", "0"))) or {}
        c4 = row.get("c4Expected")
        lines.append(
            f"| {role} | {fmt(row['wallMs'])} | {fmt(row['processCpuMs'])} | "
            f"{row['publication']['objects']}/{row['publication']['dataWireBytes']} | "
            f"{row['receive']['objects']}/{row['receive']['dataWireBytes']} | "
            f"{fmt(c4['publication']) + '/' + fmt(c4['receive']) if c4 else 'n/a'} | "
            f"{fmt(row.get('c4Matches'))} | "
            f"{fmt((worker.get('workerPeakRssBytesMax') or 0) / 1048576, 2)} | "
            f"{fmt(worker.get('workerCpuMs'))} |")
    totals = result["totals"]
    lines.append(f"| total | {fmt(totals['requestWallMsSum'])} | "
                 f"{fmt(totals['processCpuMsSum'])} | "
                 f"{totals['publicationObjects']}/{totals['publicationDataWireBytes']} | "
                 f"{totals['receiveObjects']}/{totals['receiveDataWireBytes']} | "
                 f"{fmt((result['c4'] or {}).get('total_pub')) + '/' + fmt((result['c4'] or {}).get('total_recv'))} | "
                 f"{fmt((result['c4'] or {}).get('observedMatches'))} | "
                 f"{fmt(totals['workerPeakRssBytesMax'] / 1048576, 2)} | "
                 f"{fmt(totals['workerCpuMsSum'])} |")
    lines.append("")
    c4 = result.get("c4")
    if c4 is None and result.get("scenario") not in (None, "normal"):
        lines.append("- C4: not applicable (the training request failed or was cancelled "
                     "before any contribution object was published)")
    if c4:
        lines.append(f"- C4 predicted: versions={c4['versions']} total_pub={c4['total_pub']} "
                     f"total_recv={c4['total_recv']} remote_contributions="
                     f"{c4['remote_contributions']}; observed "
                     f"total_pub={c4.get('observedTotalPub', 'n/a')} "
                     f"total_recv={c4.get('observedTotalRecv', 'n/a')} "
                     f"matches={c4.get('observedMatches', 'n/a')}")
    if result.get("providerResources"):
        sampled = ", ".join(
            f"provider{key}: VmHWM={fmt((item.get('vmHwmBytes') or 0) / 1048576, 2)} MiB "
            f"cpuTicks={fmt(item.get('cpuTicks'))} samples={fmt(item.get('samples'))}"
            for key, item in sorted(result["providerResources"].items()))
        lines.append("- launcher-sampled Provider process (verify phase; 100 ms cadence): " + sampled)
    lines.append("- phase split (ms, exclusive wall; status reporting is every 1000 ms):")
    for role, split in result["phaseSplitMs"].items():
        parts = " ".join(f"{name}={fmt(value)}" for name, value in split.items()
                         if value is not None)
        lines.append(f"  - {role}: {parts}")
    for role, worker in result["workerUsage"].items():
        reuse = worker["runnerReuse"]
        lines.append(f"- provider{role}: workerCount={worker['workerCount']} "
                     f"runnerReuse(lookup={reuse['lookup']} hit={reuse['lookup_hit']} "
                     f"miss={reuse['lookup_miss']} bind={reuse['bind_publisher']} "
                     f"published={reuse['reuse_published']}) "
                     f"onnxLoads={[(o['cacheHit'], o['loads'], o['hits']) for o in worker['onnxSessionLoads']]}")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("work_roots", nargs="+", type=Path)
    parser.add_argument("--json-out", type=Path, default=None)
    parser.add_argument("--no-table", action="store_true")
    parser.add_argument("--candidate", default=None,
                        help="candidate commit or label recorded alongside the runs")
    args = parser.parse_args(argv)
    results = []
    for root in args.work_roots:
        if not (root / "evidence").is_dir():
            print(f"missing evidence directory under {root}", file=sys.stderr)
            return 2
        results.append(summarize_work_root(root.resolve(), args.candidate))
    payload = {"schema": "spec294-t007-accounting-v1", "runs": results}
    if args.json_out is not None:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(payload, ensure_ascii=False, indent=2,
                                            sort_keys=True) + "\n", encoding="utf-8")
    if not args.no_table:
        print(json.dumps(payload, ensure_ascii=False, indent=2, sort_keys=True))
        print()
        for result in results:
            print(render_table(result))
            print()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
