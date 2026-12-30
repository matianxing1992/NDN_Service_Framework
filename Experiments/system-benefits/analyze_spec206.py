#!/usr/bin/env python3
"""Recompute Spec206 outcomes from actor records and relay packet captures."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def read_jsonl(path):
    return [json.loads(line) for line in Path(path).read_text().splitlines()]


def task_input(row):
    code = "M" if row["class"] == "memory" else "C"
    return f"T205|M|{code}|{row['task']:010d}|private-input".ljust(64, "_")


def capture_bytes(directory, manifest, run, window_ns):
    name = run["id"] + "-relay-any"
    record = manifest["capture"][name]
    require(record["interface"] == "any" and record["exit"] == 0 and
            record["drops"] == 0 and record["started_ns"] < run["origin_ns"] and
            record["stopped_ns"] >= run["origin_ns"] + window_ns,
            "incomplete relay capture")
    path = directory / record["pcap"]
    require(path.name == name + ".pcap" and path.stat().st_size > 24,
            "wrong or empty relay capture")
    result = subprocess.run(
        ["tshark", "-r", str(path), "-Y", "ip", "-T", "fields",
         "-e", "frame.time_epoch", "-e", "ip.len",
         "-E", "separator=,", "-E", "occurrence=f"],
        capture_output=True, text=True, check=True, timeout=60)
    anchor = manifest["clock_anchor"]
    first = run["origin_ns"]
    last = first + window_ns
    packets = 0
    total = 0
    for line in result.stdout.splitlines():
        fields = line.split(",")
        require(len(fields) == 2 and fields[0] and fields[1],
                "unreadable IP packet in relay capture")
        seconds, _, fraction = fields[0].partition(".")
        wall_ns = int(seconds) * 10**9 + int(fraction[:9].ljust(9, "0"))
        monotonic_ns = anchor["mono_ns"] + wall_ns - anchor["wall_ns"]
        if first <= monotonic_ns < last:
            ip_bytes = int(fields[1])
            require(20 <= ip_bytes <= 65535, "invalid IP packet length")
            packets += 1
            total += ip_bytes
    require(packets > 0, "no IP packets during measurement")
    return {"ip_bytes": total, "ip_packets": packets, "pcap_sha256": digest(path),
            "scope": "all relay interface IP transmissions in planned window"}


def grpc_outcomes(directory, manifest, run, tasks, window_ms):
    log = (directory / run["user_log"]).read_text().splitlines()
    published = {}
    terminals = {}
    attempts = 0
    attempt_limit = 2 if manifest.get("equal_attempts") is True else 3
    attempt_counts = {}
    for line in log:
        if line.startswith("GRPC_REQUEST_PUBLISHED "):
            match = re.fullmatch(
                r"GRPC_REQUEST_PUBLISHED request_id=(\d+) "
                r"monotonic_s=([\d.]+) planned_monotonic_s=([\d.]+)", line)
            require(match is not None, "malformed gRPC publication")
            task = int(match.group(1))
            require(task not in published, "duplicate gRPC publication")
            published[task] = (float(match.group(2)), float(match.group(3)))
        elif line.startswith("GRPC_REQUEST_TERMINAL_JSON "):
            row = json.loads(line[len("GRPC_REQUEST_TERMINAL_JSON "):])
            task = row["task"]
            require(task not in terminals, "duplicate gRPC terminal")
            terminals[task] = row
        elif line.startswith("GRPC_FAILOVER_ATTEMPT "):
            attempts += 1
            if attempt_limit == 2:
                match = re.match(r"GRPC_FAILOVER_ATTEMPT request_id=(\d+) attempt=(\d+) "
                                 r"provider=(drone[12]) ", line)
                require(match is not None, "malformed gRPC failover attempt")
                task = int(match.group(1))
                endpoints = attempt_counts.setdefault(task, [])
                require(int(match.group(2)) == len(endpoints) + 1 and
                        match.group(3) not in endpoints, "repeated or missing gRPC attempt")
                endpoints.append(match.group(3))
    expected = {row["task"] for row in tasks}
    require(set(published) == expected and set(terminals) == expected,
            "incomplete gRPC task cohort")
    services = {}
    health_checks = 0
    origin_s = run["origin_ns"] / 1e9
    task_busy = manifest["condition"] == "task-busy"
    for node in ("drone1", "drone2"):
        trace = None
        if task_busy:
            index = 0 if node == "drone1" else 1
            reference = manifest["availability_trace"]["files"][index]
            trace_path = directory / reference["file"]
            require(digest(trace_path) == reference["sha256"],
                    "gRPC task-busy trace digest")
            trace = json.loads(trace_path.read_text())

        def constrained(at_s):
            if trace is None or at_s < origin_s:
                return False
            elapsed_ms = (at_s - origin_s) * 1000
            state = True
            for change in trace["changes"]:
                if change["offset_ms"] > elapsed_ms:
                    break
                state = change["available"]
            return not state

        path = directory / (run["id"] + "-" + node + ".jsonl")
        for row in read_jsonl(path):
            require(row["provider"] == node, "gRPC provider record identity")
            if row["event"] == "health":
                if task_busy:
                    require(row["status"] == "SERVING",
                            "task-specific pressure leaked into generic health")
                if origin_s <= row["started_monotonic_s"] < origin_s + window_ms / 1000.0:
                    health_checks += 1
                continue
            require(row["event"] == "service", "unknown gRPC provider event")
            task = int(row["request_id"])
            require(task in expected and row["request_name"] == task_input(tasks[task - 1])
                    and row["status"] in ("OK", "UNAVAILABLE", "RESOURCE_EXHAUSTED",
                                          "DEADLINE_EXCEEDED", "INVALID_ARGUMENT")
                    and row["completed_monotonic_s"] >= row["started_monotonic_s"],
                    "unbound gRPC service execution")
            if task_busy and row["status"] in ("OK", "RESOURCE_EXHAUSTED"):
                specialty = "compute" if node == "drone1" else "memory"
                require(type(row.get("admission_monotonic_ns")) is int,
                        "gRPC task admission timestamp missing")
                should_reject = (constrained(row["admission_monotonic_ns"] / 1e9) and
                                 tasks[task - 1]["class"] == specialty)
                require((row["status"] == "RESOURCE_EXHAUSTED") == should_reject,
                        "gRPC task-specific admission contradicts trace")
            services.setdefault(task, []).append(row)
    outcomes = []
    for task in tasks:
        task_id = task["task"]
        planned_s = origin_s + task["arrival_ms"] / 1000.0
        published_s, logged_planned_s = published[task_id]
        terminal = terminals[task_id]
        require(abs(logged_planned_s - planned_s) <= 0.001 and
                published_s >= planned_s - 0.001 and
                terminal["task"] == task_id and
                terminal["status"] in ("OK", "GLOBAL_DEADLINE_EXCEEDED",
                                        "UNAVAILABLE", "DEADLINE_EXCEEDED",
                                        "RESOURCE_EXHAUSTED", "BAD_ECHO",
                                        "WRONG_PROVIDER", "WRONG_REQUEST",
                                        "LATE_REPLY", "NO_RESPONSE"),
                "gRPC planned arrival/terminal mismatch")
        events = services.get(task_id, [])
        completed = [row for row in events if row["status"] == "OK"]
        if terminal["success"]:
            matching = [row for row in completed
                        if row["provider"] == terminal["provider"] and
                        row["completed_monotonic_s"] <=
                        planned_s + terminal["latency_ms_from_planned"] / 1000.0 + 0.001]
            require(terminal["status"] == "OK" and matching and
                    terminal["response"] == "Hello, " + task_input(task) and
                    terminal["latency_ms_from_planned"] < 2000.0,
                    "gRPC client success lacks bound handler")
        else:
            require(terminal["status"] != "OK", "gRPC false success state")
        late = sum(row["completed_monotonic_s"] >= planned_s + 2.0
                   for row in completed)
        correct = terminal["success"] and len(completed) == 1 and late == 0
        outcomes.append({"task": task_id, "success": correct,
                         "client_success": terminal["success"],
                         "latency_ms": terminal["latency_ms_from_planned"],
                         "provider": terminal["provider"],
                         "executions": len(completed),
                         "duplicate_executions": max(0, len(completed) - 1),
                         "late_executions": late})
    if attempt_limit == 2:
        require(set(attempt_counts) == expected and
                all(1 <= len(peers) <= 2 for peers in attempt_counts.values()),
                "gRPC per-request attempt budget mismatch")
    require(len(tasks) <= attempts <= len(tasks) * attempt_limit,
            "gRPC attempt budget mismatch")
    return outcomes, health_checks, attempts


def feedback_retry_policy(manifest):
    """Bind the policy name to the archive schema this analyzer accepts."""
    from run_dynamic import RESERVE_RETRY_POLICY, RETRY_POLICY, WINDOW_SCHEMA
    policy = manifest.get("retry_policy")
    require(policy in (RETRY_POLICY, RESERVE_RETRY_POLICY),
            "wrong feedback retry policy")
    require(policy != RESERVE_RETRY_POLICY or manifest.get("schema") == WINDOW_SCHEMA,
            "reserve-last-empty policy outside feedback window")
    return policy


def validate_user_retry_flags(flags, policy):
    """The User argv must declare exactly the policy recorded in the archive."""
    from run_dynamic import RESERVE_RETRY_POLICY
    expected = "1" if policy == RESERVE_RETRY_POLICY else None
    require(flags.get("--reserve-last-retry") == expected,
            "retry policy option mismatch")


def validate_reserve_retry(records, tasks, origin, window_ack_ms):
    """Independently replay when two empty settlements must postpone attempt 3."""
    submitted, settled, selected = {}, {}, {}
    indices = {"attempt_submitted": submitted, "attempt_settled": settled,
               "ack_selection": selected}
    for row in records:
        table = indices.get(row.get("event"))
        if table is None:
            continue
        key = row["sequence"], row["attempt"]
        require(key not in table, "duplicate attempt record")
        table[key] = row

    for task in tasks:
        sequence = task["task"]
        deadline = origin + task["arrival_ms"] * 1_000_000 + 2_000_000_000
        empty_count = 0
        for number in (1, 2):
            following = submitted.get((sequence, number + 1))
            if following is None:
                continue
            key = sequence, number
            require(key in submitted and key in settled and key in selected,
                    "missing retry evidence")
            attempt, end = submitted[key], settled[key]
            require(attempt["request_id"] == end["request_id"], "retry identity mismatch")
            require(end["reason"] in ("empty", "declined") and
                    (end["reason"] == "empty") == (selected[key]["selected"] == ""),
                    "unsafe retry decision")
            begin, stop = attempt["begin_ns"], end["settled_ns"]
            require(begin <= stop <= following["begin_ns"] < deadline, "retry order")
            if end["reason"] == "empty":
                local_ms = min(600, (deadline - begin) // 1_000_000)
                require(stop >= begin + local_ms * 1_000_000, "premature empty settlement")
                empty_count += 1
            window_ns = (250 if sequence == 1 else window_ack_ms) * 1_000_000
            if empty_count == 2 and deadline - stop >= 2 * window_ns:
                require(following["begin_ns"] >= stop + (deadline - stop) // 2,
                        "reserved retry before half remaining hold")


def validate_feedback_archive(directory, manifest, tasks):
    """Validate the whole block only after the runner has released its resources."""
    from run_dynamic import (FEEDBACK_ARMS, RESERVE_RETRY_POLICY, window_cell, WINDOW_SCHEMA,
                             availability_traces, feedback_context)
    window = manifest["schema"] == WINDOW_SCHEMA
    policy = feedback_retry_policy(manifest)
    require(("ack_ms" not in manifest) if window else manifest.get("ack_ms") == 250,
            "wrong scope or value for ACK window")

    require(manifest["condition"] == "task-busy"
            and manifest["post_selection_wait"] is True and manifest["recovery_condition"] == "prepared"
            and manifest["record_oracle"]["qualified"] is True
            and manifest["force_unavailable"] is False and not manifest.get("first_failure")
            and manifest["topology"] == {"links": [["gs", "relay"], ["relay", "drone1"],
                                                   ["relay", "drone2"]],
                                        "mbps": 1000, "delay_ms": 10, "loss_percent": 0},
            "wrong feedback treatment")
    for key, value in (("window_ms", 60000), ("period_ms", 4700), ("handler_ms", 5),
                       ("logical_deadline_ms", 2000), ("max_attempts", 3), ("dwell_ms", 0),
                       ("attempt_ms", 600), ("settling_idle_ms", 10000)):
        require(manifest[key] == value, "feedback budget changed: " + key)
    require(all(manifest.get(key) is True for key in
                ("writer_released", "network_stopped", "workspace_unlocked")),
            "incomplete feedback cleanup")
    labels = ["controller", "gs-nfd", "relay-nfd", "drone1-nfd", "drone2-nfd"]
    require(set(manifest["routing"]) == {name[:-4] + "-routing.txt" for name in labels[1:]},
            "missing route evidence")
    for field in ("configuration", "ndn_certificates", "routing"):
        for filename, expected in manifest[field].items():
            require(Path(filename).name == filename and digest(directory / filename) == expected,
                    "changed " + field + " evidence")
    require("root.cert" in manifest["ndn_certificates"] and
            any(key.endswith("-ecdsa.cert") for key in manifest["ndn_certificates"]),
            "missing public trust material")
    seed = manifest["seed"]
    references = manifest["availability_trace"]
    profile = references["profile"]
    paired = window and profile == "window-paired"
    shortage = window and profile == "shortage"
    crossing = window and profile == "window-crossing"
    require((profile == "fast" or paired or shortage or crossing) and len(references["files"]) == 2,
            "wrong feedback profile")
    require(not shortage or seed == 30300, "wrong shortage seed")
    require(not crossing or (30399 <= seed <= 30411 and policy != RESERVE_RETRY_POLICY),
            "wrong crossing seed or retry rule")
    classes = (["compute"] * 13 if crossing else
               ["compute"] + ["memory"] * 12 if paired else
               [("compute", "compute", "memory", "memory")[(seed + i) % 4] for i in range(13)])
    require([task["class"] for task in tasks] == classes, "feedback task phase mismatch")
    traces = availability_traces(profile, 60000, seed)
    for i, trace in enumerate(traces):
        path = directory / f"availability-{i}.json"
        require(references["files"][i] == {"file": path.name, "producer": trace["producer"],
                                           "sha256": digest(path)}
                and json.loads(path.read_text()) == trace, "feedback trace mismatch")
    controller = Path(manifest["actor_environment"]["controller"]["NDNSF_CONTROLLER_CERT_FILE"])
    require(controller.name.endswith("-ecdsa.cert") and
            controller.name in manifest["ndn_certificates"], "missing Controller signing pin")
    require(manifest["commands"]["controller"][:3] == [
        "/usr/local/bin/App_ServiceController", "--controller-prefix", "/example/hello/controller"],
        "controller command changed")
    last_end = manifest["started"]["mono_ns"]
    for run in manifest["runs"]:
        label, arm = run["id"], run["arm"]
        tag = run["cell"] if window else arm
        if window:
            require(window_cell(tag) == (arm, run["ack_ms"]), "wrong window treatment")
        require(arm in FEEDBACK_ARMS and label == f"b{seed}-d0-p4700-{tag}"
                and run["user_exit"] == 0 and run["ack_all"] is (arm != "FEEDBACK")
                and run["exclude_declined"] is True and run["filter_resources"] is (arm != "ACK_ALL"),
                "feedback actor policy mismatch")
        labels.extend(label + suffix for suffix in ("-user", "-drone1", "-drone2", "-capture-relay-any"))
        capture = manifest["capture"][label + "-relay-any"]
        require(last_end <= run["started"]["mono_ns"] <= capture["started_ns"] < run["origin_ns"]
                and run["origin_ns"] + 60000000000 <= capture["stopped_ns"] <= run["ended"]["mono_ns"],
                "overlapping or incomplete feedback windows")
        last_end = run["ended"]["mono_ns"]
        require(capture["pcap"] == label + "-relay-any.pcap" and
                digest(directory / capture["pcap"]) == capture["sha256"], "capture changed")
        for suffix in ("-user", "-drone1", "-drone2"):
            command = manifest["commands"][label + suffix]
            flags = dict(zip(command[1::2], command[2::2], strict=True))
            role = "user" if suffix == "-user" else "provider"
            require(flags.get("--crossing-seed") ==
                    (str(seed) if crossing and suffix == "-drone2" else None),
                    "wrong crossing provider or seed")
            require(len(flags) * 2 + 1 == len(command)
                    and command[0] == "/usr/local/bin/ndnsf-dynamic-" + role
                    and Path(flags["--records"]).name == label + suffix + ".jsonl"
                    and flags["--window-ms"] == "60000"
                    and flags["--mode"] == "SOLICIT" and flags["--session"] == run["session"]
                    and flags["--group"] == run["group"], "actor invocation mismatch")
            if suffix == "-user":
                if crossing:
                    timing_env = manifest["actor_environment"][label + suffix]
                    require(timing_env.get("NDNSF_CONTROL_TIMING") == "1"
                            and timing_env.get("NDNSF_TIMELINE_TRACE_SAMPLE_RATE") == "1",
                            "missing crossing receipt timing")
                require(flags.get("--close-on-best") == ("1" if tag == "F250best" else None),
                        "early closure option mismatch")
                require(flags.get("--study-ack-ms") == (str(run["ack_ms"]) if window else None),
                        "window option mismatch")
                require(flags["--period-ms"] == "4700" and Path(flags["--task-plan"]).name == "task-plan.json"
                        and flags["--participation-study"] == flags["--exclude-declined"] == "1"
                        and flags["--filter-resources"] == str(int(run["filter_resources"])),
                        "user flags mismatch")
                validate_user_retry_flags(flags, policy)
                user_records = read_jsonl(directory / (label + "-user.jsonl"))
                strategies = [row for row in user_records
                              if row.get("event") == "strategy"]
                require(len(strategies) == 1
                        and strategies[0].get("close_on_best", False) is (tag == "F250best")
                        and strategies[0].get("retry_policy") == policy,
                        "retry policy strategy mismatch")
                if tag == "F250best":
                    selections = [row for row in user_records
                                  if row.get("event") == "ack_selection"]
                    require(selections, "best closure selections missing")
                    for selection in selections:
                        calls = selection.get("coverage_calls")
                        closed = selection.get("coverage_closed")
                        require(isinstance(calls, int) and calls >= 0
                                and isinstance(closed, bool),
                                "best closure observation missing")
                        if selection.get("sequence") != 1 and selection.get("candidates"):
                            require(calls > 0,
                                    "best closure hook missing for received offers")
                    require(any(selection["coverage_closed"] for selection in selections),
                            "best closure never triggered")
                if policy == RESERVE_RETRY_POLICY:
                    validate_reserve_retry(user_records, tasks, run["origin_ns"],
                                           run["ack_ms"])
            else:
                trace = traces[0 if suffix == "-drone1" else 1]
                require(flags["--identity"] == trace["producer"]
                        and flags["--recovery-condition"] == "prepared"
                        and flags["--force-unavailable"] == flags["--dwell-ms"] == "0"
                        and flags.get("--joint-shortage") == ("1" if shortage or crossing else None)
                        and Path(flags["--availability-trace"]).name ==
                        references["files"][0 if suffix == "-drone1" else 1]["file"]
                        and flags["--ack-all"] == str(int(run["ack_all"])) and
                        flags["--task-busy"] == "1" and flags["--handler-ms"] == "5",
                        "provider flags mismatch")
        receipt = run["record_oracle"]
        inputs = ["task-plan.json", "availability-0.json", "availability-1.json"]
        inputs.extend(label + suffix for suffix in ("-user.jsonl", "-drone1.jsonl", "-drone2.jsonl"))
        require(receipt["context"] == feedback_context(manifest, run)
                and receipt["inputs"] == {name: digest(directory / name) for name in inputs}
                and receipt["exit"] == 0 and receipt["output"] == label + "-record-oracle.log"
                and digest(directory / receipt["output"]) == receipt["output_sha256"]
                and json.loads((directory / receipt["output"]).read_text()) == receipt["result"],
                "feedback receipt or inputs changed")
    require(last_end <= manifest["ended"]["mono_ns"] and
            sorted(labels) == sorted(child["label"] for child in manifest["children"]),
            "incomplete feedback child roster")
    for field in ("session", "group"):
        require(len({run[field] for run in manifest["runs"]}) == len(manifest["runs"]), "reused " + field)
    return traces[0]["changes"]


def arrival_eligibility(task, changes, shortage):
    full = next(change["available"] for change in reversed(changes)
                if change["offset_ms"] <= task["arrival_ms"])
    return full if shortage else task["class"] == "memory" or full


def window_measurements(records, outcomes, origin, tasks):
    """Timing only. The installed oracle already validated every submission and match."""
    starts = {r["sequence"]: r for r in records
              if r["event"] == "attempt_submitted" and r["attempt"] == 1}
    selections = {r["sequence"]: r for r in records
                  if r["event"] == "ack_selection" and r["attempt"] == 1}
    published, matched = {}, {}
    for r in records:
        if r["event"] == "ack_lifecycle":
            target = published if r["state"] == "REQUEST_PUBLISHED" else matched
            target.setdefault(r["request_id"], []).append(r["mono_ns"])

    def span(end, start):
        return (end - start) / 1e6 if end is not None and start is not None else None

    for row in outcomes:
        task = row["task"]
        planned = origin + tasks[task - 1]["arrival_ms"] * 1000000
        start = starts.get(task, {})
        request = start.get("request_id")
        begin = start.get("begin_ns")
        decision = selections.get(task, {})
        callback = decision.get("mono_ns")
        pub = next(iter(published.get(request, [])), None)
        matches = matched.get(request, [])
        cost = span(callback, planned)
        row["first"] = {
            "callback_cost_ms": min(2000, cost) if cost is not None else 2000,
            "status": ("unsubmitted" if not start else "absent" if not decision else
                       "late" if cost >= 2000 else "selected" if decision["selected"] else "empty"),
            "provider": decision.get("selected"), "matched": len(matches),
            "effective_ack_ms": start.get("effective_ack_ms"),
            "submit_ms": span(begin, planned), "publish_ms": span(pub, begin),
            "after_publish_ms": span(callback, pub),
            "after_match_ms": span(callback, max(matches, default=None)),
        }


def analyze(directory, oracle, *, ndnsf_only=False):
    directory = Path(directory)
    manifest_path = directory / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    equal = manifest.get("equal_attempts") is True
    coarse = manifest["schema"] == "ndnsf-spec207-coarse-v1"
    window = manifest["schema"] == "ndnsf-feedback-window-v1"
    audited = window or manifest["schema"] == "ndnsf-feedback-ablation-v2"
    profile = manifest.get("availability_trace", {}).get("profile")
    shortage = window and profile in ("shortage", "window-crossing")
    feedback = audited or manifest["schema"] == "ndnsf-feedback-ablation-v1"
    require(not manifest.get("cleanup_errors") and manifest.get("children") and
            all(child["exit"] == 0 for child in manifest["children"]),
            "incomplete cleanup or abnormal process exit")
    require(manifest["schema"] in ("ndnsf-feedback-window-v1", "ndnsf-spec206-comparison-v1", "ndnsf-spec207-coarse-v1",
                                   "ndnsf-feedback-ablation-v1", "ndnsf-feedback-ablation-v2") and
            manifest["status"] == ("RUN_COMPLETE" if feedback else "ACTORS_COMPLETE_UNQUALIFIED") and
            (manifest["condition"] in ("task-busy", "offline") if coarse else
             manifest["condition"] in ("offline", "busy", "stable", "task-busy")),
            "incomplete comparison archive")
    if equal:
        require(manifest["schema"] == "ndnsf-spec206-comparison-v1" and
                manifest["condition"] == "offline" and
                manifest["max_attempts"] == 2 and manifest["logical_deadline_ms"] == 2000 and
                manifest["baseline_attempt_ms"] == 600 and
                manifest["attempt_ms"] == 600 and
                manifest["handler_ms"] == 5 and
                manifest["window_ms"] == 60000 and manifest["period_ms"] == 4700 and
                manifest["availability_trace"]["profile"] == "fast" and
                not ndnsf_only,
                "equal-attempts control schema")
    else:
        require(manifest.get("max_attempts", 3) == 3,
                "unexpected attempt budget without explicit opt-in")
    plan_path = directory / "task-plan.json"
    require(digest(plan_path) == manifest["task_plan"]["sha256"],
            "task plan hash mismatch")
    plan = json.loads(plan_path.read_text())
    tasks = plan["tasks"]
    require(plan["window_ms"] == manifest["window_ms"] and
            plan["period_ms"] == manifest["period_ms"] and
            len(tasks) == (plan["window_ms"] + plan["period_ms"] - 1) // plan["period_ms"],
            "task plan mismatch")
    for index, row in enumerate(tasks):
        require(set(row) == {"task", "arrival_ms", "class"} and
                row["task"] == index + 1 and
                row["arrival_ms"] == index * plan["period_ms"] and
                row["class"] in ("compute", "memory"),
                "task plan row mismatch")
    require(not ndnsf_only or not (coarse or feedback), "single-arm scope requires matched comparison")
    require(manifest.get("arm_scope") == ("ndnsf-only" if ndnsf_only else None),
            "unexpected comparison scope")
    arms = (["FEEDBACK", "ACK_ALL"] if feedback else
            ["SOLICIT", "ADS_COARSE"] if coarse else
            ["SOLICIT"] if ndnsf_only else ["SOLICIT", "NSC", "GRPC"])
    offset = manifest["seed"] % len(arms)
    expected = arms[offset:] + arms[:offset]
    if window:
        from run_dynamic import window_order
        expected = window_order(manifest["seed"], manifest["availability_trace"]["profile"],
                                best_pair="F250best" in manifest["arm_order"])
    elif audited:
        from run_dynamic import feedback_order
        expected = feedback_order(manifest["seed"])
    require(manifest["arm_order"] == expected and
            [run["cell" if window else "arm"] for run in manifest["runs"]] == expected and
            len({run["id"] for run in manifest["runs"]}) == len(expected),
            "missing, duplicate or misordered comparison arms")
    if audited:
        changes = validate_feedback_archive(directory, manifest, tasks)
    runs = []
    for run in manifest["runs"]:
        if run["arm"] == "GRPC":
            outcomes, health_checks, attempts = grpc_outcomes(
                directory, manifest, run, tasks, plan["window_ms"])
            native = None
        else:
            require(digest(oracle) == manifest["binaries"][str(oracle)],
                    "native oracle differs from recorded binary")
            result = subprocess.run(
                [str(oracle), "--manifest", str(manifest_path), "--run-id", run["id"]],
                capture_output=True, text=True, timeout=30,
                env=dict(os.environ, LD_LIBRARY_PATH="/usr/local/lib") if audited else None)
            require(result.returncode == 0,
                    "native oracle rejected " + run["id"] + ": " + result.stderr.strip())
            native = json.loads(result.stdout)
            require(native["qualified"] is True and native["tasks"] == len(tasks),
                    "native oracle incomplete")
            if audited:
                require(native == run["record_oracle"]["result"] and native["run_id"] == run["id"]
                        and native.get("retry_policy") == manifest.get("retry_policy")
                        and digest(oracle) == run["record_oracle"]["binary_sha256"],
                        "feedback native replay differs from original receipt")
            incorrect = set(native["incorrect_tasks"])
            require(all(1 <= task <= len(tasks) for task in incorrect),
                    "native incorrect task identity")
            records = read_jsonl(directory / (run["id"] + "-user.jsonl"))
            outcomes = []
            for row in records:
                if row.get("event") == "terminal":
                    task = (row["sequence"] if feedback or run["arm"] == "SOLICIT" else
                            int(row["command"][9:19]))
                    client_success = row["terminal"] == "success"
                    outcomes.append({"task": task,
                                     "success": client_success and task not in incorrect,
                                     "client_success": client_success,
                                     "latency_ms": (row["terminal_ns"] -
                                                    run["origin_ns"] -
                                                    tasks[task - 1]["arrival_ms"] * 1000000) / 1e6,
                                     "provider": row.get("success_provider", row.get("target"))})
            require(len(outcomes) == len(tasks), "native outcome count mismatch")
            if audited:
                require(sorted(row["task"] for row in outcomes) == list(range(1, 14)),
                        "feedback outcome identity")
                for row in outcomes:
                    task = tasks[row["task"] - 1]
                    row.update({"class": task["class"],
                                "a_eligible_at_arrival": arrival_eligibility(
                                    task, changes, shortage)})
                    if profile == "window-crossing":
                        slot = (task["task"] - 2 + max(0, manifest["seed"] - 30400)) % 6
                        first = task["task"] == 1
                        row["eligible"] = "both" if first else "AB"[slot % 2]
                        row["b_delay_ms"] = 0 if first else (0, 165, 230)[slot // 2]
                        require(row["a_eligible_at_arrival"] == (row["eligible"] != "B"),
                                "crossing eligibility mismatch")
            if window:
                window_measurements(records, outcomes, run["origin_ns"], tasks)
            require(sum(row["success"] for row in outcomes) == native["successes"] and
                    sum(row["client_success"] for row in outcomes) == native["client_successes"],
                    "native corrected outcome mismatch")
            health_checks = None
            if feedback or run["arm"] in ("SOLICIT", "ADS_COARSE"):
                attempts = sum(row.get("event") == "attempt_submitted" for row in records)
                terminal_attempts = [row["attempts"] for row in records
                                     if row.get("event") == "terminal"]
                require(len(terminal_attempts) == len(tasks) and
                        all(type(count) is int and 0 <= count <= (2 if equal else 3)
                            for count in terminal_attempts),
                        "native per-task attempt budget mismatch")
                require(attempts == sum(terminal_attempts),
                        "native terminal/submission attempt count mismatch")
            else:
                lines = (directory / run["user_log"]).read_text().splitlines()
                counted = [re.fullmatch(
                    r"NSC_REQUEST_RESULT request_id=(\d+) status=(?:SUCCESS|FAILURE) "
                    r"latency_ms=\d+ attempts=(\d+) provider=\S+ "
                    r"published_monotonic_ms=[\d.]+", line)
                    for line in lines if line.startswith("NSC_REQUEST_RESULT ")]
                require(len(counted) == len(tasks) and all(counted),
                        "NSC attempt accounting incomplete")
                counts = [int(row.group(2)) for row in counted]
                attempts = sum(counts)
                if equal:
                    require({int(row.group(1)) for row in counted} == {t["task"] for t in tasks}
                            and all(1 <= count <= 2 for count in counts),
                            "NSC per-request attempt budget mismatch")
                    require(len(tasks) <= attempts <= len(tasks) * 2,
                            "native attempt budget mismatch")
                else:
                    require(len(tasks) <= attempts <= len(tasks) * 3,
                            "native attempt budget mismatch")
        diagnostics = None
        if coarse:
            selected = [row for row in records
                        if row.get("event") == "advertisement_selection"]
            ages = [(row["mono_ns"] - row["snapshot"]["published_ns"]) / 1e6
                    for row in selected]
            require(all(age >= 0 for age in ages), "future selected snapshot")
            diagnostics = {
                "selected_advertisement_age_ms": ages,
                "selected_long_advertisements": sum(
                    row["snapshot"]["expires_ns"] - row["snapshot"]["published_ns"]
                    == 120000000000 for row in selected),
                "selected_short_statuses": sum(
                    row["snapshot"]["expires_ns"] - row["snapshot"]["published_ns"]
                    == 2500000000 for row in selected),
                "failed_invocations": attempts - sum(row["success"] for row in outcomes),
                "status_queries": sum(row.get("event") == "refresh_interest" for row in records),
                "accepted_initial_ads": sum(
                    row.get("event") == "snapshot_accepted"
                    and row.get("source") == "SVS-advertisement"
                    and row["mono_ns"] < run["origin_ns"] for row in records),
            }
        if feedback:
            starts = {(row["sequence"], row["attempt"]): row["begin_ns"] for row in records
                      if row.get("event") == "attempt_submitted"}
            decisions = [row for row in records if row.get("event") == "ack_selection"]
            selections = {(row["sequence"], row["attempt"]): row for row in decisions}
            require(len(starts) == attempts and len(selections) == len(decisions)
                    and selections.keys() <= starts.keys(), "duplicate or unbound selection")
            timings = []
            for key, begin in starts.items():
                row = selections.get(key)
                if row is not None:
                    require(row["mono_ns"] >= begin, "selection precedes submission")
                timings.append({"task": key[0], "attempt": key[1],
                                "decision": ("absent" if row is None else
                                             "selected" if row["selected"] else "empty"),
                                "callback_ms": (None if row is None else
                                                (row["mono_ns"] - begin) / 1e6)})
                if audited:
                    for src, dest in (("candidate_count", "candidates"),
                                      ("resource_eligible", "resource_eligible"),
                                      ("remaining", "remaining")):
                        timings[-1][dest] = row[src] if row is not None else None
            diagnostics = {
                "decisions": timings,
                "coordination_ms": [r["callback_ms"] for r in timings
                                    if r["callback_ms"] is not None],
                "failed_attempts": attempts - sum(row["success"] for row in outcomes),
                "ineligible_executions": sum(
                    row.get("event") == "execution" and row.get("eligible") is False
                    and row.get("begin_ns", 0) >= run["origin_ns"]
                    for node in ("drone1", "drone2")
                    for row in read_jsonl(directory / (run["id"] + "-" + node + ".jsonl"))),
            }
            if audited:
                diagnostics.update(
                    explicit_declines=sum(row.get("event") == "attempt_settled" and
                                          row["reason"] == "declined" for row in records),
                    eligible_executions=sum(row.get("event") == "execution" and row["eligible"]
                                            and row["begin_ns"] >= run["origin_ns"]
                                            for node in ("drone1", "drone2")
                                            for row in read_jsonl(directory / (run["id"] + "-" + node + ".jsonl"))),
                    empty_selections=sum(row["decision"] == "empty" for row in timings),
                    absent_selections=sum(row["decision"] == "absent" for row in timings))
        traffic = capture_bytes(directory, manifest, run, plan["window_ms"] * 1000000)
        runs.append({"arm": run["arm"], "condition": manifest["condition"],
                     "run_id": run["id"], "tasks": len(tasks),
                     "successes": sum(row["success"] for row in outcomes),
                     "client_successes": sum(row.get("client_success", row["success"])
                                             for row in outcomes),
                     "outcomes": outcomes, "health_checks": health_checks,
                     "duplicate_executions": native["duplicate_executions"] if native else
                                             sum(row["duplicate_executions"] for row in outcomes),
                     "late_executions": native["late_executions"] if native else
                                        sum(row["late_executions"] for row in outcomes),
                     "attempts": attempts,
                     "diagnostics": diagnostics,
                     "native_receipt": native, "traffic": traffic})
        if window:
            runs[-1].update(cell=run["cell"], ack_ms=run["ack_ms"])
    result = {
            "schema": "ndnsf-feedback-window-reanalysis-v1" if window else
            "ndnsf-feedback-reanalysis-v2" if audited else
            "ndnsf-feedback-reanalysis-v1" if feedback else
            "ndnsf-spec207-reanalysis-v1" if coarse else "ndnsf-spec206-reanalysis-v1",
            "scope": "record/capture consistency, not standalone signature re-verification",
            "purpose": "qualification" if plan["window_ms"] == 60000 else "wiring",
            "manifest_sha256": digest(manifest_path), "plan_sha256": digest(plan_path),
            "analyzer_sha256": digest(__file__), "runs": runs}
    if audited and manifest["retry_policy"] == "reserve-last-empty-v1":
        result["retry_policy"] = manifest["retry_policy"]
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive")
    parser.add_argument("--ndnsf-only", action="store_true",
                        help="expect an explicitly declared SOLICIT-only matched run")
    parser.add_argument("--oracle", default="/usr/local/bin/ndnsf-dynamic-oracle")
    args = parser.parse_args()
    print(json.dumps(analyze(args.archive, Path(args.oracle), ndnsf_only=args.ndnsf_only),
                     sort_keys=True))
