#!/usr/bin/env python3
"""Summarize Spec 294 T007 installed-training evidence from one or more work roots.

Reads only files the installed MiniNDN launcher and the installed Provider wrote
under `<work-root>/evidence/`; it never launches actors or changes run state:

  record.json                    deployment, phases, checks, cleanup receipt
  probe-prepare.log              SHARD_ROLE rows (rows per role), mode, layout
  probe-verify.log               REPORT line, request lifecycle timestamps
  probe-resume.log               restored version, request and optimizer digests
  provider-*.log                 NDNSF_DI_WORKER_USAGE, runner reuse, cache
  provider-statistics-*.jsonl    per-request wall/CPU and network transfers

For each work root it reports: candidate identity (prefix and binary digests),
effective sample count, samples/second, per-end wall and process CPU, worker
peak RSS, publication/receive logical object counts and data wire bytes, the
per-version logical publication table predicted by the C4 contract, and the
available phase split from the probe/Provider logs. Missing phase timings are
null, including when an earlier build did not instrument a particular phase.

Usage:
  summarize-spec294-accounting.py WORK_ROOT [WORK_ROOT ...]
      [--json-out PATH] [--no-table] [--candidate COMMIT]

The script only needs read access to the work roots; run it with the same user
that may read them (`sudo -n` for `/var/lib/ndnsf-experiments`).
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from collections import Counter
from pathlib import Path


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


def parse_verify(text: str, request_id: str | None = None) -> dict:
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
            if note.startswith(("failure code=", "cancel finalPhase=")) and failure is None:
                fields = dict(part.split("=", 1) for part in note.split()[1:] if "=" in part)
                failure = {
                    "code": fields.get("code") or fields.get("failureCode"),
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
    fields = dict(note.split("=", 1) for note in notes if "=" in note)
    timer = re.search(r"NDNSF_DI_NATIVE_CORE_TIMER requestId=(\S+)", text)
    request_id = request_id or fields.get("training-request-id") or (timer[1] if timer else None)
    # Failed probes continue with ordinary inference. Match complete request IDs
    # so its Selection and unrelated grant responses never time the training.
    token = re.compile(r"(?<!\S)requestId=" + re.escape(request_id) + r"(?!\S)") if request_id else None
    points = [(ts, line) for ts, line in timestamped_lines(text)
              if token and request_id in line and token.search(line)]
    cancellation_receipts = [r for r in cancellation_receipts
                             if request_id and r["requestId"] == request_id]
    cancellation = cancellation_receipts[-1] if cancellation_receipts else None
    if failure is not None:
        failure.setdefault("requestId", request_id)
        if cancellation is not None:
            failure["cancellationReceipt"] = cancellation

    def marker(name, after=None):
        return next((ts for ts, line in points
                     if (after is None or ts >= after) and name in line), None)

    selection = {}
    providers = {}
    for _, line in points:
        if "NDNSF_COLLAB_ASSIGNMENT_SELECTED " in line:
            assignment = dict(re.findall(r"\b(role|providerName)=(\S+)", line))
            if assignment.get("role", "").startswith("trainer-"):
                providers[assignment["role"]] = assignment.get("providerName")
        elif "NDNSF_DI_NATIVE_SELECTION_COMMITTED " in line:
            selection = dict(re.findall(r"\b(attemptEpoch|planDigest)=(\S+)",
                                        line.partition(" selectedRolesJson=")[0]))
    if providers:
        selection["providerByRole"] = providers
    core_timer = marker("NDNSF_DI_NATIVE_CORE_TIMER")
    ack_closed = marker("NDNSF_DI_NATIVE_ACK_CLOSED", core_timer)
    selection_committed = marker("NDNSF_DI_NATIVE_SELECTION_COMMITTED", core_timer)
    response_audit = None
    if selection_committed is not None:
        response_audit = marker("NDNSF_PUBLICATION_AUDIT role=user type=RESPONSE validated=true ",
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
        if note.startswith("qwen-update "):
            update = dict(re.findall(r"\b(plan|optimizer)=(\S+)", note))
            if "optimizer" in update:
                digests["optimizerDigest"] = update["optimizer"]
            if "plan" in update:
                digests["trainingPlanDigest"] = update["plan"]
        for key, field in (("result-digest=", "resultDigest"),
                           ("parameter-digest=", "parameterDigest"),
                           ("prediction-digest=", "predictionDigest"),
                           ("restore-digest=", "restoreDigest"),
                           ("optimizer-digest=", "optimizerDigest")):
            if note.startswith(key) and field not in digests:
                digests[field] = note[len(key):].strip()
    return {"checks": checks, "report": report, "lifecycle": lifecycle,
            "scenario": scenario, "failure": failure, "notes": notes,
            "requestId": request_id, "selection": selection,
            "trainingUs": int(fields["training-us"]) if "training-us" in fields else None,
            "restoredVersion": (int(fields["restored-version"])
                                if "restored-version" in fields else None),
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
        "request_begin_to_cancellation_receipt_ms": delta("core_timer_ts",
                                                          "cancellation_receipt_ts"),
        "first_to_last_log_ms": delta("first_log_ts", "last_log_ts"),
    }


ROUND_LOG_RE = re.compile(r"^probe-(verify|resume|evaluate)(?:-(\d+))?\.log$")


def discover_rounds(evidence: Path) -> list[dict]:
    """Read one unnumbered run or numbered cold/warm runs, including restarts."""
    rounds: dict[int, dict] = {}
    for path in sorted(evidence.glob("probe-*.log")):
        match = ROUND_LOG_RE.match(path.name)
        if match:
            rounds.setdefault(int(match.group(2) or 1), {})[match.group(1)] = path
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


def c4_expectation(mode: str, replicas: int, steps: int, rounds: int,
                   hierarchical: bool = False) -> dict:
    """Logical publications and remote consumptions predicted by the C4 contract.

    DP: N roles x B buckets per step, each member's GRADIENT read by the other
    N-1 members (B=1 object bucket per training object in this fixture).
    FedAvg: (N-1) remote DELTA consumptions per round plus one shared candidate
    read by the N-1 non-coordinator roles; START/DECISION/ADVANCE fan out to
    those same N-1 roles.
    """
    n = replicas
    if hierarchical:
        if n != 4:
            raise ValueError("hierarchical reduction requires four training roles")
        if mode == "sync-dp" and steps > 0:
            versions, contributions = steps, 6
            per_version = dict(coordinator_pub=5, coordinator_recv=8, leader_pub=4,
                               leader_recv=5, member_pub=3, member_recv=4)
        elif mode == "fedavg" and rounds > 0:
            # The second leader replaces its own DELTA with a group sum
            # and receives one member DELTA in place of the coordinator.
            versions, contributions = rounds, 3
            per_version = dict(coordinator_pub=4, coordinator_recv=8, leader_pub=3,
                               leader_recv=5, member_pub=3, member_recv=4)
        else:
            raise ValueError("expected positive steps or rounds for hierarchical reduction")
        totals = {key: count * versions for key, count in per_version.items()}
        totals["member_pub"] += 1
        totals["leader_pub"] += 1
        totals["coordinator_recv"] += 3
        def total(direction):
            return (totals["coordinator_" + direction] + totals["leader_" + direction] +
                    2 * totals["member_" + direction])

        return dict(versions=versions, total_pub=total("pub"), total_recv=total("recv"),
                    remote_contributions=contributions * versions, per_version=per_version, **totals)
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
    metrics = ("dataWireBytes", "tensorBytes", "interestCount", "retryCount")
    result = {kind: dict.fromkeys(("objects", *metrics), 0) for kind in ("publication", "receive")}
    for item in transfers:
        bucket = result.get(item.get("kind"))
        if bucket is None:
            continue
        bucket["objects"] += int(item.get("objects", 0))
        for key in metrics:
            bucket[key] += int(item.get(key, {}).get("observedTotal", 0))
    return result


def provider_suffix(identity: str) -> str:
    """Map a Provider identity to the short statistics/log suffix used by the
    launcher: /example/hello/provider3 -> 3, /example/hello/provider -> 0."""
    match = re.search(r"provider(\d*)$", identity or "")
    if not match:
        return ""
    return match.group(1) if match.group(1) else "0"


def summarize_round_statistics(evidence: Path, round_entries: list[dict], round_count: int) -> None:
    """Attach cumulative and per-round Provider request rows.

    The launcher snapshots each round's cumulative `provider-statistics-*.jsonl`
    under `evidence/round-<i>/`. Count occurrences so repeated request/role
    rows in one run stay visible to the per-round check.
    """
    seen = Counter()
    for entry in round_entries:
        counts = Counter()
        directory = evidence / f"round-{entry['round']}"
        # Older single-request runs only have the final statistics. Do not
        # infer missing snapshots for repeated cold and warm requests.
        if not directory.is_dir() and round_count == 1 and entry["round"] == 1:
            directory = evidence
        files = sorted(directory.glob("provider-statistics-*.jsonl"))
        if (directory / "provider-statistics.jsonl").is_file():
            files.append(directory / "provider-statistics.jsonl")
        requests = []
        for stats in files:
            label = stats.stem.replace("provider-statistics-", "").lstrip("-") or "0"
            for row in summarize_statistics(stats):
                key = (row.get("requestId") or "", str(row.get("role") or ""))
                row["statisticsFile"] = str(stats.relative_to(evidence))
                row["providerLabel"] = label
                counts[key] += 1
                row["newInRound"] = counts[key] > seen[key]
                requests.append(row)
        seen |= counts
        entry["providerRequests"] = requests
        new_rows = [row for row in requests
                    if row["newInRound"] and str(row["role"]).startswith("trainer-")]
        entry["newRequests"] = len(new_rows)
        entry["newRequestWallMs"] = round(sum(row["wallMs"] or 0 for row in new_rows), 3)
        entry["newRequestProcessCpuMs"] = round(sum(row["processCpuMs"] or 0 for row in new_rows), 3)
        entry["newPublicationObjects"] = sum(row["publication"]["objects"] for row in new_rows)
        entry["newReceiveObjects"] = sum(row["receive"]["objects"] for row in new_rows)
        if "verify" in entry:
            verify = entry["verify"]
            # The first-to-last span already includes waits on other threads. Match only the
            # SDK request, excluding cumulative history, independent resumes and CLI requests.
            matches = [row["phases"].get("role-training") or {} for row in new_rows
                       if row["role"] == "trainer-0" and row["requestId"] and
                       row["requestId"] == verify.get("requestId")]
            phase = matches[0] if len(matches) == 1 else {}
            start, end = phase.get("firstStartedSteadyNs"), phase.get("lastFinishedSteadyNs")
            span = (end - start if type(start) is int and type(end) is int and 0 <= start <= end
                    else None)
            elapsed = verify.get("trainingUs")
            verify["trainer0SpanMs"] = round(span / 1e6, 3) if span is not None else None
            verify["outsideTrainer0Ms"] = (round((elapsed * 1000 - span) / 1e6, 3)
                                           if span is not None and elapsed is not None else None)


def summarize_training_wait(work: dict) -> dict:
    """Keep old unclassified waits distinct from an observed request without waits."""
    phases = work.get("phases") or {}
    wait = phases.get("role-training-wait") or {}
    calls = wait.get("calls")
    if ("role-training-wait" not in phases and work.get("phaseComplete") is True and
            (phases.get("role-training") or {}).get("calls")):
        # The native recorder creates the phase on its first call.
        calls = 0
    groups = {}
    for key, value in (work.get("counts") or {}).items():
        match = re.fullmatch(r"training-wait-([A-Z_]+)-(calls|ns)", key)
        if match:
            groups.setdefault(match[1], {"calls": None, "ns": None})[match[2]] = value
    coverage = None
    delta = None
    if (groups or calls == 0) and work.get("phaseComplete") is not False:
        coverage = (all(type(v) is int and v >= 0 for pair in groups.values()
                        for v in pair.values()) and
                    sum(pair["calls"] for pair in groups.values()) == calls)
        # The per-kind clock samples are just inside the original wait scope.
        if coverage and wait.get("exclusiveWallNs") is not None:
            delta = wait["exclusiveWallNs"] - sum(pair["ns"] for pair in groups.values())
    return {"calls": calls, "byKind": groups if groups or calls == 0 else None,
            "coverageMatches": coverage, "scopeMinusClassifiedNs": delta}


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
            "providerIndex": provider_suffix(row.get("provider")),
            "requestId": row.get("requestId"),
            "attemptEpoch": row.get("attemptEpoch"),
            "planDigest": row.get("planDigest"),
            "completionAdmitted": row.get("completionAdmitted"),
            "wallMs": round((finished - started) / 1e6, 3)
                      if started is not None and finished is not None else None,
            "processCpuMs": round((cpu_finish - cpu_start) / 1e6, 3)
                            if cpu_start is not None and cpu_finish is not None else None,
            "publication": transfers["publication"],
            "receive": transfers["receive"],
            "interestsReceived": transfers["receive"]["interestCount"],
            "failureReason": row.get("failureReason"),
            "stoppedByUpstream": row.get("stoppedByUpstream"),
            "cacheObservations": row.get("cacheObservations") or [],
            "fixedRoleCacheMisses": counts.get("fixedRole.cacheMisses", 0),
            "fixedRoleCacheHits": counts.get("fixedRole.cacheHits", 0),
            "fixedSourceFetchedObjects": counts.get("fixedSource.fetchedObjects", 0),
            "fixedSourceFetchedPlaintextBytes": counts.get("fixedSource.fetchedPlaintextBytes", 0),
            "artifactCacheMisses": counts.get("core.artifactRetrievedObjects", 0),
            "phaseComplete": work.get("phaseComplete"),
            "activeSpans": work.get("activeSpans"),
            "droppedSpans": work.get("droppedSpans"),
            "phases": work.get("phases") or {},
            "counts": counts,
        })
        if str(row.get("role", "")).startswith("trainer-"):
            rows[-1]["trainingWait"] = summarize_training_wait(work)
    return rows


def phase_ms(phases: dict, name: str, field: str = "exclusiveWallNs") -> float | None:
    entry = phases.get(name)
    if not isinstance(entry, dict) or entry.get(field) is None:
        return None
    return round(entry[field] / 1e6, 3)


def summarize_attempt(parsed: dict, phase: dict, samples: int | None) -> dict:
    """Use the API request interval, excluding model preparation and the prediction oracle."""
    report = parsed["report"] or {}
    if (phase.get("exit") != 0 or phase.get("timeout") or not report.get("total") or
            report.get("failed") or report.get("passed") != report.get("total")):
        samples = None
    elapsed = parsed["trainingUs"]
    return {
        "requestId": parsed["requestId"],
        "selection": parsed["selection"],
        "restoredVersion": parsed["restoredVersion"],
        "report": parsed["report"],
        "observations": [note for note in parsed["notes"]
                         if note.startswith(("holdout-loss=", "initial-prediction=",
                                             "reloaded-prediction=", "progress ", "qwen-update",
                                             "trainable-bytes=", "leaseDrainConfirmed="))],
        "scenario": parsed["scenario"],
        "failure": parsed["failure"],
        "scenarioBoundary": phase.get("scenarioBoundary"),
        "cancellationReceiptOk": phase.get("cancellationReceiptOk"),
        "digests": parsed["digests"],
        "lifecycleMs": lifecycle_deltas(parsed["lifecycle"]),
        "failedChecks": [c for c in parsed["checks"] if not c["passed"]],
        "exit": phase.get("exit"),
        "seconds": phase.get("seconds"),
        "trainingUs": elapsed,
        "effectiveSamples": samples,
        "samplesPerSecond": round(samples * 1e6 / elapsed, 3) if samples and elapsed else None,
    }


def summarize_work_root(path: Path, candidate: str | None = None) -> dict:
    evidence = path / "evidence"
    record = read_json(evidence / "record.json") or {}
    prepare_text = read_text(evidence / "probe-prepare.log")
    verify_text = read_text(evidence / "probe-verify.log")
    prepare = parse_prepare(prepare_text)
    verify = parse_verify(verify_text)
    # The launcher's top-level verify receipt describes the first (cold) request.
    round_discovery = discover_rounds(evidence)
    if not verify_text and round_discovery and round_discovery[0].get("verify"):
        verify = parse_verify(read_text(round_discovery[0]["verify"]))
    mode = record.get("mode") or prepare.get("mode") or "sync-dp"
    replicas = int(record.get("providers") or prepare.get("replicas") or 1)
    steps = int(record.get("steps") or prepare.get("layout_steps") or 0)
    rounds = int(record.get("rounds") or prepare.get("layout_rounds") or 0)
    scenario_name = verify.get("scenario") or record.get("scenario") or "normal"
    recovery = bool(record.get("adamw_resume"))
    phases = record.get("phases") or {}
    phase_by_round = {item["round"]: item for item in phases.get("rounds", [])}
    round_count = record.get("verify_repeat") or len(phase_by_round) or len(round_discovery) or 1
    shard_rows = sum(item["rows"] for item in prepare["shards"])
    # Qwen partitions one pass across commits. The synthetic FedAvg
    # fixture still reads the entire shard in each round.
    local = record.get("local_steps")
    samples = shard_rows
    if mode == "fedavg":
        if record.get("dataset") == "qwen":
            if (record.get("optimizer") not in ("sgd", "local-adamw") or type(local) is not int or
                    rounds * local != 32 or rounds != prepare["layout_rounds"] or
                    replicas != 4 or shard_rows != 256):
                samples = None
        else:
            samples *= rounds
    if (scenario_name != "normal" or
            [item["role"] for item in prepare["shards"]] != list(range(replicas))):
        samples = None
    evaluate_text = read_text(evidence / "probe-evaluate.log")
    evaluate = parse_evaluate(evaluate_text) if evaluate_text else None
    round_entries = []
    for item in round_discovery:
        phase = phase_by_round.get(item["round"], phases.get("verify") or {})
        entry = {"round": item["round"], "warm": item["round"] > 1,
                 "verifyLog": item.get("verify").name if item.get("verify") else None,
                 "evaluateLog": item.get("evaluate").name if item.get("evaluate") else None}
        if item.get("verify"):
            parsed = parse_verify(read_text(item["verify"]))
            entry["verify"] = summarize_attempt(parsed, phase, samples)
        if phase.get("cli"):
            cli = phase["cli"]
            cli_text = read_text(evidence / "probe-cli.log")
            reports = [json.loads(line.split(" ", 1)[1])
                       for line in (cli_text.splitlines() or cli.get("checks", []))
                       if line.startswith("NDNSF_DI_TRAINING_RESULT ")]
            request_id = reports[0].get("requestId") if len(reports) == 1 else None
            cli_probe = parse_verify(cli_text, request_id)
            entry["cli"] = {"requestId": request_id, "selection": cli_probe["selection"],
                            "lifecycleMs": lifecycle_deltas(cli_probe["lifecycle"]),
                            "matchesSdk": cli.get("matchesSdk"), "exit": cli.get("exit"),
                            "result": reports[0] if len(reports) == 1 else None}
        if recovery:
            resume_log = item.get("resume")
            entry["resumeLog"] = resume_log.name if resume_log else None
            restored = parse_verify(read_text(resume_log) if resume_log else "")
            # The fixed AdamW workload saves version 2 of four equal global batches.
            remaining = (samples // 2 if samples and steps == 4 and
                         restored["restoredVersion"] == 2 else None)
            entry["resume"] = summarize_attempt(restored, phase.get("resume") or {}, remaining)
            full = entry.get("verify") or {}
            resume = entry["resume"]
            entry["recoveryMatches"] = bool(
                full.get("effectiveSamples") and resume["effectiveSamples"] and
                full.get("restoredVersion") == 0 and
                phase.get("pid") and phase["resume"].get("pid") and
                phase["pid"] != phase["resume"]["pid"] and
                full.get("requestId") and resume["requestId"] and
                full["requestId"] != resume["requestId"] and
                all(full["digests"].get(k) and full["digests"][k] == resume["digests"].get(k)
                    for k in ("parameterDigest", "optimizerDigest", "predictionDigest")))
        if item.get("evaluate"):
            parsed_eval = parse_evaluate(read_text(item["evaluate"]))
            entry["evaluate"] = {
                "report": (parsed_eval or {}).get("report"),
                "observations": (parsed_eval or {}).get("notes"),
                "failedChecks": [c for c in (parsed_eval or {}).get("checks", []) if not c["passed"]],
            }
        for name in ("verify", "resume", "cli", "evaluate"):
            if name in entry:
                measured = phase if name == "verify" else phase.get(name) or {}
                entry[name].update({key: measured.get(key) for key in
                                    ("seconds", "pid", "command", "exit", "timeout", "requester",
                                     "routerBytes", "actors", "source_tree_hidden")})
                if record.get("sites") and "siteBytes" in measured:
                    entry[name]["siteBytes"] = measured["siteBytes"]
        round_entries.append(entry)
    if round_entries:
        summarize_round_statistics(evidence, round_entries, round_count)
    # A later installation at this path cannot identify an earlier run.
    binaries = record.get("binaryDigests") or {}

    cold = (round_entries[0].get("verify") or {}) if round_entries else {}
    verify_seconds = cold.get("seconds")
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
    # Each request has its own final COMPLETE, including the independent resume.
    expected = None
    if replicas and (steps or rounds) and scenario_name == "normal":
        hierarchical = record.get("hierarchical", False)
        attempts = {"verify": c4_expectation(mode, replicas, steps, rounds, hierarchical)}
        if recovery:
            resumed = c4_expectation(mode, replicas, steps - 2, 0)
            # The saver sends one extra START(0) carrying the protected state
            # to every member before the ordinary START(2) and START(3).
            resumed["coordinator_pub"] += 1
            resumed["total_pub"] += 1
            resumed["member_recv"] += 1
            resumed["total_recv"] += replicas - 1
            attempts["resume"] = resumed
        if record.get("check_cli"):
            attempts["cli"] = attempts["verify"]
        expected = {"singleRequest": attempts["verify"], "repeatedRounds": round_count,
                    "per_version": attempts["verify"]["per_version"]}
        if recovery:
            expected["resumeRequest"] = attempts["resume"]
        for key in ("versions", "coordinator_pub", "member_pub", "coordinator_recv",
                    "member_recv", "total_pub", "total_recv", "remote_contributions"):
            expected[key] = round_count * sum(attempt[key] for attempt in attempts.values())
        if hierarchical:
            for key in ("leader_pub", "leader_recv"):
                expected[key] = round_count * attempts["verify"][key]
        expected["observedTotalPub"] = totals["publicationObjects"]
        expected["observedTotalRecv"] = totals["receiveObjects"]

        # The same trainer appears in both processes. Compare every role once per
        # request and reject missing/duplicate rows even when global totals agree.
        assignments = {}
        for entry in round_entries:
            for kind, target in attempts.items():
                run = entry.get(kind) or {}
                request_id = run.get("requestId")
                if not request_id:
                    continue
                for role_index in range(replicas):
                    prefix = "coordinator" if role_index == 0 else "member"
                    if hierarchical and role_index == 2:
                        prefix = "leader"
                    assignments[(request_id, f"trainer-{role_index}")] = (
                        entry["round"], kind, target[prefix + "_pub"], target[prefix + "_recv"],
                        run.get("selection") or {})

        def check_rows(rows, round_index=None, cumulative=False):
            seen = set()
            providers = set()
            plans = {}
            roles = {}
            matched = True
            for row in rows:
                key = (row.get("requestId"), row.get("role"))
                if key not in assignments or key in seen:
                    row["c4Matches"] = False
                    matched = False
                    continue
                seen.add(key)
                index, kind, want_pub, want_recv, selection = assignments[key]
                got_pub, got_recv = row["publication"]["objects"], row["receive"]["objects"]
                row["trainingRun"] = f"{index}/{kind}"
                row["c4Expected"] = {"publication": want_pub, "receive": want_recv}
                provider = (row["requestId"], row["provider"])
                plan = plans.setdefault(row["requestId"], row["planDigest"])
                epoch = "2" if kind == "resume" else "1"
                # Older or quiet logs can omit the Selection. Report missing
                # fields separately while still rejecting any observed mismatch.
                selected = selection.get("providerByRole") or {}
                fields = ((selection.get("attemptEpoch"), epoch),
                          (selection.get("planDigest"), plan),
                          (selected.get(row["role"]), row["provider"]))
                selection_ok = all(a == b for a, b in fields if a is not None)
                if selected and (len(selected) != replicas or row["role"] not in selected):
                    selection_ok = False
                row["selectionMatches"] = (None if selection_ok and any(a is None for a, _ in fields)
                                           else selection_ok)
                row["completionMatches"] = (row["completionAdmitted"] is True and
                                            row["stoppedByUpstream"] is False and
                                            not row["failureReason"])
                in_round = (round_index is None or index == round_index or
                            (cumulative and index < round_index))
                row["c4Matches"] = (in_round and str(row["attemptEpoch"]) == epoch and
                                    selection_ok and row["completionMatches"] and
                                    bool(plan) and row["planDigest"] == plan and
                                    bool(row["provider"]) and provider not in providers and
                                    got_pub == want_pub and got_recv == want_recv)
                providers.add(provider)
                matched = matched and row["c4Matches"]
                label = row["role"] if kind == "verify" else f"{kind}/{row['role']}"
                roles[label] = {"pub": got_pub, "recv": got_recv, "expectedPub": want_pub,
                                "expectedRecv": want_recv, "match": row["c4Matches"]}
            count = round_count if round_index is None else (round_index if cumulative else 1)
            return {"pub": sum(row["publication"]["objects"] for row in rows),
                    "recv": sum(row["receive"]["objects"] for row in rows),
                    "expectedPub": expected["total_pub"] * count // round_count,
                    "expectedRecv": expected["total_recv"] * count // round_count,
                    "match": matched and len(seen) == replicas * len(attempts) * count,
                    "roles": roles}

        expected["observedMatches"] = check_rows(trainer_rows)["match"]
        for entry in round_entries:
            rows = [row for row in entry.get("providerRequests", [])
                    if str(row["role"]).startswith("trainer-")]
            snapshot = check_rows(rows, entry["round"], cumulative=True)
            entry["c4"] = check_rows([row for row in rows if row["newInRound"]], entry["round"])
            entry["c4"]["snapshotMatches"] = snapshot["match"]
            entry["c4"]["match"] &= snapshot["match"]
            expected["observedMatches"] &= entry["c4"]["match"]
    # Use exclusive wall time so nested training work is counted only once.
    phase_names = ["provider-handler", "provider-role-join", "fixed-source-fetch",
                   "fixed-source-decode", "dependency-prefetch-worker",
                   "tensor-output-publication", "tensor-manifest-readiness-wait",
                   "role-training", "role-training-wait", "training-compute",
                   "training-update", "training-aggregate", "training-reduce",
                   "training-parameter-digest", "training-ready-optimizer-digest",
                   "training-result-optimizer-digest", "training-commit",
                   "training-save", "training-restore", "training-release",
                   "training-shard", "training-shard-read", "training-shard-parse",
                   "training-shard-canonical", "training-shard-rows", "training-publish"]
    phase_split = {}
    for row in trainer_rows:
        role = str(row["role"])
        if row.get("trainingRun"):
            role = f"{row['trainingRun']}/{role}"
        phase_split[role] = {name: phase_ms(row["phases"], name) for name in phase_names}
    resources = record.get("resources") or {}
    provider_resources = {}
    for identity, sample in (resources.get("providers") or {}).items():
        provider_resources[provider_suffix(identity)] = sample
    cleanup = record.get("cleanup") or {}
    processes = cleanup.get("processes") or []
    preparation = phases.get("prepare") or {}
    ready = phases.get("readySeconds")
    prepared = preparation.get("seconds")
    result = {
        "workRoot": str(path),
        "candidate": candidate,
        "prefix": record.get("prefix"),
        "binaries": binaries,
        "preparationSeconds": prepared,
        **({"globalBatchDigests": preparation["globalBatchDigests"]}
           if "globalBatchDigests" in preparation else {}),
        "prepareCommand": preparation.get("command"),
        "prepareExit": preparation.get("exit"),
        "prepareDigests": dict(line.split(None, 1) for line in preparation.get("lines", [])
                               if re.match(r"^(?:\w+_DIGEST|BASE_SHA256)\s+\S", line)),
        "clockTicksPerSecond": record.get("clock_ticks_per_second"),
        "readySeconds": ready,
        "deploymentAfterPrepareSeconds": (round(ready - prepared, 3)
                                          if ready is not None and prepared is not None else None),
        "providers": [{key: item.get(key) for key in
                       ("role", "node", "identity", "pid", "cpus", "ready", "skipped")}
                      for item in phases.get("providers", [])],
        "launcherError": (record.get("error") or "").strip().rpartition("\n")[-1] or None,
        "links": (phases.get("topology") or {}).get("links"),
        "configuration": {
            "mode": mode,
            "replicas": replicas,
            "steps": steps,
            "rounds": rounds,
            "localSteps": local,
            "optimizer": record.get("optimizer"),
            "learningRate": record.get("learning_rate"),
            "adamEpsilon": record.get("adam_epsilon"),
            "adamwResume": recovery,
            "checkCli": record.get("check_cli"),
            "verifyRepeat": record.get("verify_repeat"),
            "placement": record.get("placement") or "dynamic",
            "dataset": record.get("dataset", "synthetic"),
            "topology": record.get("topology"),
            "topologySha256": record.get("topology_sha256"),
            "sites": record.get("sites"),
            "slowProviderIndex": record.get("slow_provider_index"),
            "lookaheadRoles": record.get("lookahead_roles", []),
            "hierarchical": record.get("hierarchical", False),
            "compactShards": record.get("compact_shards", False),
            "binaryOptimizerDigest": record.get("configuration", {}).get(
                "binaryOptimizerDigest", False),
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
            "effectiveSamples": cold.get("effectiveSamples"),
            "shards": prepare["shards"],
            "samplesPerSecond": cold.get("samplesPerSecond"),
            "trainingUs": cold.get("trainingUs"),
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
            "leftoverProcesses": cleanup.get("leftover_processes"),
            "nfdProcesses": cleanup.get("nfd_processes"),
            "processExits": [{item.get("label"): item.get("exit")} for item in processes],
            "processes": [{key: item.get(key) for key in ("label", "pid", "exit", "forced")}
                          for item in processes],
            "removedSockets": cleanup.get("removed_sockets"),
            "remainingSockets": cleanup.get("remaining_sockets"),
            "stopError": cleanup.get("stop_error"),
            "cleanupError": cleanup.get("cleanup_error"),
            "workRootRemoved": cleanup.get("work_root_removed"),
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
    if cfg.get("hierarchical"):
        lines.append(f"- binaryOptimizerDigest={cfg.get('binaryOptimizerDigest', False)}")
    if cfg.get("compactShards"):
        lines.append("- compactShards=True")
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
    lines.append(f"- effective samples={fmt(samples['effectiveSamples'])} ({rows}); "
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
        for kind in ("verify", "resume"):
            run = entry.get(kind)
            if run:
                parts.append(f"{kind} samples={fmt(run['effectiveSamples'])} "
                             f"training-us={fmt(run['trainingUs'])} "
                             f"samples/s={fmt(run['samplesPerSecond'])}")
        measured = entry.get("verify") or {}
        if measured.get("trainer0SpanMs") is not None:
            parts.append(f"trainer-0-span-ms={fmt(measured['trainer0SpanMs'], 3)} "
                         f"outside-trainer-0-ms={fmt(measured['outsideTrainer0Ms'], 3)}")
        if "resume" in entry:
            parts.append(f"restored-version={fmt(entry['resume']['restoredVersion'])} "
                         f"recovery-matches={entry['recoveryMatches']}")
        if "cli" in entry:
            parts.append(f"CLI-matches-SDK={fmt(entry['cli']['matchesSdk'])}")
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
            for direction, traffic in (entry.get("verify") or {}).get("siteBytes", {}).items():
                lines.append(f"- {direction} verify TX {traffic['txBytes']} bytes, "
                             f"peer RX {traffic['rxBytes']} bytes")
            lines.append("| role | wall ms | process CPU ms | pub obj/bytes | recv obj/bytes | "
                         "C4 pub/recv | C4 match | Provider VmHWM MiB | Provider CPU ticks |")
            lines.append("|---|---|---|---|---|---|---|---|---|")
            rows = [row for row in (entry.get("providerRequests") or [])
                    if row.get("newInRound") and str(row.get("role", "")).startswith("trainer-")]
            rows.sort(key=lambda item: str(item["role"]))
            for row in rows:
                role = str(row["role"])
                if row.get("trainingRun"):
                    role = f"{row['trainingRun']}/{role}"
                want = row.get("c4Expected") or {}
                kind = row.get("trainingRun", "1/verify").split("/")[-1]
                actors = (entry.get(kind) or {}).get("actors") or {}
                sampled = actors.get("provider" + row["providerIndex"]) or {}
                hwm = sampled.get("vmHwmBytes")
                lines.append(
                    f"| {role} | {fmt(row['wallMs'])} | {fmt(row['processCpuMs'])} | "
                    f"{row['publication']['objects']}/{row['publication']['dataWireBytes']} | "
                    f"{row['receive']['objects']}/{row['receive']['dataWireBytes']} | "
                    f"{str(want['publication']) + '/' + str(want['receive']) if want else 'n/a'} | "
                    f"{fmt(row.get('c4Matches'))} | "
                    f"{fmt(hwm / 1048576 if hwm is not None else None, 2)} | "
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
        if row.get("trainingRun"):
            role = f"{row['trainingRun']}/{role}"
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
        lines.append("- C4: not applicable for injected failure or cancellation")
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
    lines.append("")
    lines.append("| trainer | wait calls | coverage | scope minus classified ns | kind calls/ns |")
    lines.append("|---|---|---|---|---|")
    for row in result["requests"]:
        wait = row.get("trainingWait") or {}
        groups = wait.get("byKind")
        details = " ".join(f"{name} {fmt(pair['calls'])}/{fmt(pair['ns'])}"
                           for name, pair in sorted((groups or {}).items()))
        role = f"{row['trainingRun']}/{row['role']}" if row.get("trainingRun") else row["role"]
        lines.append(f"| {role} | {fmt(wait.get('calls'))} | {fmt(wait.get('coverageMatches'))} | "
                     f"{fmt(wait.get('scopeMinusClassifiedNs'))} | "
                     f"{details or ('none' if groups == {} else 'n/a')} |")
    lines.append("")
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
