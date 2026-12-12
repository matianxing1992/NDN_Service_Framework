#!/usr/bin/env python3
"""Qualify native lease recovery after Requester exit or Selection loss."""

import argparse
from contextlib import nullcontext
import json
import os
from pathlib import Path
import re
import runpy
import shlex
import shutil
import sys
import time

ROOT = Path(__file__).resolve().parents[2]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path, help="installed native stack prefix")
    parser.add_argument("--output-dir", required=True, type=Path, help="new evidence directory")
    parser.add_argument("--network-loss", action="store_true",
                        help="publish Selection while Requester egress is blocked")
    parser.add_argument("--central-permit", action="store_true",
                        help="use native center admission and recover the queued request")
    args = parser.parse_args(argv)
    if os.geteuid() != 0:
        parser.error("MiniNDN requires root")
    gdb = shutil.which("gdb")
    if gdb is None:
        parser.error("this fault probe requires gdb to intercept the installed Requester")
    prefix = args.prefix.resolve(strict=True)
    output = args.output_dir.resolve()
    os.umask(0o077)
    output.mkdir()
    work = output / "work"
    work.mkdir()
    chat = runpy.run_path(str(ROOT / "tests/minindn/run-spec236-llama-chat.py"))
    folder = runpy.run_path(str(ROOT / "tests/minindn/run-spec282-gguf-folder.py"))
    workload = runpy.run_path(str(ROOT / "tests/minindn/run-spec236-native-workload.py"))
    read_rows, drop_node_egress = workload["json_rows"], workload["drop_node_egress"]
    save, sha = folder["save"], folder["sha"]
    summary_marker = "NDNSF_DI_NATIVE_TRACER_USER_REQUEST "
    submit_marker = "NDNSF_DI_NATIVE_TRACER_USER_SUBMIT "
    break_marker = "SPEC236_SELECTION_LOSS_BEFORE_CORE_COMMIT"
    gdb_commands = work / "commit-break.gdb"
    release = work / "allow-selection"
    gate = shlex.join(["timeout", "10", "sh", "-c",
                       'until test -f "$1"; do sleep 0.025; done', "_", str(release)])
    at_breakpoint = f"shell {gate}\ncontinue\n" if args.network_loss else "kill\nquit 42\n"
    gdb_commands.write_text(
        "set confirm off\n"
        "set breakpoint pending on\n"
        "set disable-randomization off\n"
        "set auto-load off\n"
        "break ndn_service_framework::ServiceUser::CommitCollaborationPlan\n"
        "commands\n"
        "silent\n"
        "disable 1\n"
        f'printf "{break_marker}\\n"\n'
        + at_breakpoint +
        "end\n"
        "run\n"
    )
    receipt = {"status": "UNQUALIFIED",
               "admission": "central-permit" if args.central_permit else "lease-only",
               "fault": "selection-network-loss" if args.network_loss else "requester-exit",
               "nfdTransport": "udp" if args.network_loss else "tcp"}
    try:
        profile, caches, (first, _), expected, _, _, wait_marker = chat["prepare_run"](
            work, output, prefix, folder, False, False, False,
            extra_requesters={"contender": "provider1"})
        profile["commands"]["provider"].extend(["--workers", "1"])
        request_policy = None
        if args.central_permit:
            conflict = runpy.run_path(str(ROOT / "tests/minindn/run-spec236-conflict-authority.py"))
            claim = {"resource": "A", "quantity": 1, "exclusive": True}
            resources = {"A": {"provider": folder["BASE"] + "/provider",
                               "capacity": 1, "exclusive": True}}
            request_policy, start_authority, _, lease_policies, _ = conflict[
                "configure_conflict_fixture"](
                    profile, work, output, prefix, folder, {"provider": claim}, resources)
            receipt["leasePolicyDigest"] = sha(lease_policies["provider"].read_bytes())
        if args.network_loss:
            # Keep control services reachable from the unaffected Requester.
            profile["actors"].update(controller="provider1", authority="provider1")
            profile["environments"]["user"]["NDN_LOG"] += ":ndn_service_framework.ServiceUser=TRACE"
        cli = prefix / folder["PATHS"]["requester"]
        receipt["artifactDigests"] = {
            name: sha((prefix / folder["PATHS"][name]).read_bytes())
            for name in ("library", "requester", "provider", "controller", "authority")
        }
        root_opts = work / "empty-options.json"
        save(root_opts, {})
        plans = {}

        requesters = [("decision-lost", "user"), ("before-expiry", "contender")]
        if not args.central_permit:
            requesters.append(("after-expiry", "contender"))
        for label, actor in requesters:
            config = json.loads(first["config"].read_bytes())
            if actor == "contender":
                config["core"]["requester_identity"] = folder["BASE"] + "/" + actor
                config["grant"]["requester_private_key_file"] = str(profile["requesterKeys"][actor])
            else:
                config["request"].update(timeout_ms=16000, ack_timeout_ms=4500)
            if request_policy is not None:
                config["conflict_admission"] = request_policy
                config["request"]["timeout_ms"] = 40000 if actor == "contender" else 16000
                config["request"]["security_policy_digest"] = sha(
                    (work / "controller" / "policy.conf").read_bytes())
            config["request"]["workload"] = {"mode": "closed-loop", "concurrency": 1}
            destination = output / (label + ".answer")
            config["turns"] = [{"input_file": str(first["input"]), "options_file": str(root_opts),
                                "output_file": str(destination)}]
            config["statistics_file"] = str(output / (label + ".statistics"))
            path = work / actor / (label + ".json")
            save(path, config)
            plans[label] = (actor, path, destination)

        def selection_loss(ndn, start, _processes):
            if args.central_permit:
                receipt["boundary"] = "authority-startup"
                receipt["providerBoots"] = start_authority(start, wait_marker)
                receipt["authorityConfigDigest"] = sha(profile["authority"].read_bytes())
            receipt["boundary"] = "decision-lost"
            actor, path, destination = plans["decision-lost"]
            child, log = start(actor, "decision-lost", [
                "env", "LC_ALL=C", gdb, "-nx", "-batch", "--return-child-result", "-x", gdb_commands,
                "--args", cli, "--config", path])
            wait_marker(child, log, break_marker, timeout=20)
            submitted, = read_rows(log, submit_marker)
            lost_id = submitted["requestId"]
            receipt["lostRequest"] = lost_id
            if args.central_permit:
                debug_log = log.read_text()
                acquired = debug_log.index(f"NDNSF_DI_CONFLICT_PERMIT_ACQUIRED requestId={lost_id}")
                if acquired >= debug_log.index(break_marker):
                    raise RuntimeError("fault did not interrupt a request holding a conflict permit")
            provider_path = output / "provider.log"
            offer, = (json.loads(line.split(' payload="', 1)[1][:-1])
                      for line in provider_path.read_text().splitlines()
                      if "NDNSF_DI_NATIVE_PROVIDER_ACK_DECISION" in line
                      and f'"request_id":"{lost_id}"' in line)
            deadline_ms = offer["expires_at_ms"]
            receipt["acceptedOfferDeadlineMs"] = deadline_ms
            backend_requests = caches[0]["directory"] / "model.requests"
            if backend_requests.exists():
                raise RuntimeError("the lost Selection started the toy backend")
            partition = (drop_node_egress(ndn.net[profile["actors"]["user"]])
                         if args.network_loss else nullcontext())
            with partition as observe:
                if args.network_loss:
                    release.touch()
                    wait_marker(child, log, f"NDNSF_DI_NATIVE_SELECTION_COMMITTED requestId={lost_id} ",
                                timeout=8)
                else:
                    code = child.wait(timeout=5)
                    debug_log = log.read_text()
                    receipt["debugExit"] = code
                    if (code != 42 or debug_log.splitlines().count(break_marker) != 1
                            or " killed]" not in debug_log or
                            "NDNSF_DI_NATIVE_SELECTION_COMMITTED" in debug_log or
                            read_rows(log, summary_marker)):
                        raise RuntimeError("aborted requester did not stop before Selection")

                receipt["boundary"] = "lease-before-expiry"
                actor, path, early_destination = plans["before-expiry"]
                before, early_log = start(actor, "before-expiry", [cli, "--config", path])
                if args.central_permit:
                    wait_marker(before, early_log, "NDNSF_DI_CONFLICT_PERMIT_QUEUED ", timeout=10)
                    queued, = read_rows(early_log, submit_marker)
                    checked_ms = time.time_ns() // 1_000_000
                    receipt["beforeExpiry"] = {"checkedMs": checked_ms, "request": queued}
                    rejected_id = None
                    if checked_ms >= deadline_ms or early_destination.exists() or backend_requests.exists():
                        raise RuntimeError("contender did not queue while the permit was still live")
                else:
                    before_exit = before.wait(timeout=15)
                    rejected, = read_rows(early_log, summary_marker)
                    rejected_id = rejected["requestId"]
                    checked_ms = time.time_ns() // 1_000_000
                    receipt["beforeExpiry"] = {"checkedMs": checked_ms, "request": rejected}
                    if (before_exit != 1 or checked_ms >= deadline_ms or early_destination.exists()
                            or rejected.get("errorCode") != "NATIVE_EXECUTION_LEASE_REJECTED"
                            or rejected.get("boundary") != "execution-lease"
                            or not rejected.get("error", "").endswith(" LEASE_CAPACITY_REJECTED")):
                        raise RuntimeError("committed lease did not occupy its slot before Selection expiry")
                if args.network_loss:
                    code = child.wait(timeout=20)
                    failed, = read_rows(log, summary_marker)
                    log_lines = log.read_text().splitlines()
                    publication, = (line for line in log_lines
                                    if "event=SELECTION_PUBLISHED " in line
                                    and f"requestId={lost_id} " in line)
                    receipt["networkFailure"] = {
                        "result": failed, "selectionPublication": publication, **observe()}
                    if (code != 1 or log_lines.count(break_marker) != 1
                            or failed["requestId"] != lost_id or failed.get("responseStatus")
                            or failed.get("errorCode") != "NATIVE_REQUEST_TIMEOUT"):
                        raise RuntimeError("published Selection did not end with the expected timeout")
            if args.network_loss:
                receipt["networkFailure"]["removed"] = True
            if destination.exists():
                raise RuntimeError("the lost Selection requester produced a result")

            receipt["boundary"] = "lease-after-expiry"
            if args.central_permit:
                after_exit = before.wait(timeout=20)
                recovered, = read_rows(early_log, summary_marker)
                text = early_log.read_text()
                contender_id = queued["requestId"]
                grant_time, = re.findall(
                    rf"^(\d+\.\d+) .*NDNSF_DI_CONFLICT_PERMIT_ACQUIRED requestId={re.escape(contender_id)}$",
                     text, re.M)
                grant_ms = int(float(grant_time) * 1000)
                if (recovered["requestId"] != contender_id or grant_ms < deadline_ms
                        or f"NDNSF_DI_CONFLICT_PERMIT_RELEASED requestId={contender_id}" not in text):
                    raise RuntimeError("the same contender did not acquire after expiry and release")
                receipt["contenderGrantMs"] = grant_ms
                destination = early_destination
            else:
                wait_seconds = max(0, (deadline_ms - time.time_ns() // 1_000_000) / 1000 + 0.1)
                if wait_seconds >= 17:
                    raise RuntimeError("offer deadline is outside the fault fixture budget")
                time.sleep(wait_seconds)
                actor, path, destination = plans["after-expiry"]
                after, log = start(actor, "after-expiry", [cli, "--config", path])
                after_exit = after.wait(timeout=18)
                recovered, = read_rows(log, summary_marker)
            receipt["recoveredRequest"] = recovered
            provider_log = provider_path.read_text()
            if (after_exit != 0 or recovered.get("status") != "executed"
                    or not recovered.get("responseStatus")
                    or recovered["requestId"] in {lost_id, rejected_id}
                    or destination.read_bytes() != expected[first["label"]]
                    or f"stage=LEASE_ACTIVATION_DONE requestId={lost_id} " in provider_log
                    or (rejected_id and f"stage=LEASE_ACTIVATION_DONE requestId={rejected_id} " in provider_log)
                    or f"stage=EXECUTION_COMPLETED status=observed requestId={recovered['requestId']} " not in provider_log
                    or backend_requests.read_text().splitlines() != [chat["PROMPT"]]):
                raise RuntimeError("the original Provider did not recover the committed lease slot")
            receipt.update(partialOutputs=0, backendCalls=1)

        startup = [(actor, marker, profile["commands"][actor], 60) for actor, marker in (
            ("controller", "ServiceController started"), ("authority", "NATIVE_GRANT_AUTHORITY_READY"),
            ("provider", "NDNSF_DI_NATIVE_PROVIDER_READY"))]
        if args.central_permit:
            startup = [entry for entry in startup if entry[0] != "authority"]
        original_argv = sys.argv
        sys.argv = original_argv[:1]
        try:
            folder["run_minindn_sessions"](
                argparse.ArgumentParser(), output, work, profile["environments"], receipt,
                actors=profile["actors"], topology=folder["TOPOLOGY"],
                startup=startup, wait_marker=wait_marker, cancel=selection_loss,
                nfd_face_protocol=receipt["nfdTransport"])
        finally:
            sys.argv = original_argv
        exits = {"decision-lost": 1 if args.network_loss else 42, "before-expiry": 1}
        if args.central_permit:
            exits["before-expiry"] = 0
        if any(row["exit"] != exits.get(row["actor"], 0) or row["forced"] for row in receipt["cleanup"]):
            raise RuntimeError("native Selection-loss fixture did not drain")
        receipt.update(status="PASS", boundary="complete", sourceConfigDigests={
            label: sha(path.read_bytes()) for label, (_, path, _) in plans.items()})
    finally:
        save(output / "result.json", receipt)
    print(f"NDNSF_DI_NATIVE_SELECTION_LOSS_TOY_OK evidence={output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
