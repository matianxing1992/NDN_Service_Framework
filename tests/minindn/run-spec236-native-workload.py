#!/usr/bin/env python3
"""Qualify closed-loop and paced full-result workloads with installed native actors."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import runpy
import signal
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
REQUEST_ROW = "NDNSF_DI_NATIVE_TRACER_USER_REQUEST "
SUBMIT_ROW = "NDNSF_DI_NATIVE_TRACER_USER_SUBMIT "
SUMMARY_ROW = "NDNSF_DI_NATIVE_REQUEST_WORKLOAD "


def json_rows(path, marker):
    return [json.loads(line[len(marker):]) for line in path.read_text().splitlines()
            if line.startswith(marker)]


def require_simultaneous_leases(lines, request_ids):
    activations = []
    completions = []
    for request_id in request_ids:
        activated, = (index for index, line in enumerate(lines)
                      if f"stage=LEASE_ACTIVATION_DONE requestId={request_id} " in line)
        completed, = (index for index, line in enumerate(lines)
                      if f"stage=EXECUTION_COMPLETED status=observed requestId={request_id} " in line)
        activations.append(activated)
        completions.append(completed)
    if max(activations) >= min(completions):
        raise RuntimeError("recovered requests did not hold both Provider leases together")


@contextmanager
def drop_node_egress(node):
    """Own a temporary egress filter on one private MiniNDN interface."""
    interface = str(node.defaultIntf())

    def tc(*arguments):
        stdout, stderr, code = node.pexec(["timeout", "5", "tc", *arguments])
        if code:
            raise RuntimeError(f"{node.name} traffic control failed: {stdout}{stderr}")
        return stdout

    def observe():
        filters = json.loads(tc("-j", "-s", "filter", "show", "dev", interface, "egress"))
        drops, = (action["stats"]["drops"]
                  for rule in filters for action in rule.get("options", {}).get("actions", [])
                  if action.get("control_action", {}).get("type") == "drop")
        if drops < 1:
            raise RuntimeError("partition filter did not drop any traffic")
        return {"node": node.name, "interface": interface, "direction": "egress",
                "droppedPackets": drops, "filters": filters}

    # Keep MiniNDN's existing root delay and bandwidth settings on this link.
    tc("qdisc", "add", "dev", interface, "clsact")
    try:
        tc("filter", "add", "dev", interface, "egress", "pref", "1",
           "matchall", "action", "drop")
        yield observe
    finally:
        tc("qdisc", "del", "dev", interface, "clsact")


def observe_provider_egress_partition(node, requester, backend_log, backend_calls_before):
    """Drop traffic only on the run-owned Provider's link after native admission."""
    cutoff = time.monotonic() + 15
    while len(backend_log.read_text().splitlines()) == backend_calls_before:
        if requester.poll() is not None or time.monotonic() >= cutoff:
            raise RuntimeError("partition request did not reach the real toy backend")
        time.sleep(0.01)

    with drop_node_egress(node) as observe:
        exit_code = requester.wait(timeout=20)
        fault = observe()
    return exit_code, dict(fault, removed=True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path, help="installed native stack prefix")
    parser.add_argument("--output-dir", required=True, type=Path, help="new evidence directory")
    args = parser.parse_args(argv)
    if os.geteuid() != 0:
        parser.error("MiniNDN requires root")
    os.umask(0o077)
    prefix = args.prefix.resolve(strict=True)
    output = args.output_dir.resolve()
    output.mkdir()
    work = output / "work"
    work.mkdir()
    chat = runpy.run_path(str(ROOT / "tests/minindn/run-spec236-llama-chat.py"))
    folder = runpy.run_path(str(ROOT / "tests/minindn/run-spec282-gguf-folder.py"))
    save, sha = (folder[name] for name in ("save", "sha"))
    receipt = {"status": "UNQUALIFIED", "boundary": "prepare"}
    try:
        contender_actor = "contender"
        profile, caches, chat_rounds, expected, _, _, wait_marker = chat["prepare_run"](
            work, output, prefix, folder, False, False, False,
            extra_requesters={contender_actor: "provider1"})
        profile["commands"]["provider"].extend(["--workers", "2"])
        # Leave enough time to observe both recovered leases active together.
        reply_delay_ms = 1000
        (output / "toy-llama-server.delay-ms").write_text(str(reply_delay_ms))
        first, second = chat_rounds
        requester_base = json.loads(first["config"].read_bytes())
        options = work / "empty-options.json"
        save(options, {})
        trials = {}
        rounds = []
        for label, concurrency, interval, count, successes in (
                ("closed-loop", 2, 0, 4, 4), ("open-loop", 1, 1, 5, 1)):
            config = dict(requester_base, request=dict(requester_base["request"]))
            config["request"]["workload"] = {
                "mode": label, "concurrency": concurrency, "interval_ms": interval}
            paths = [output / f"{label}-{index}.output" for index in range(1, count + 1)]
            config["turns"] = [{"input_file": str(first["input"]), "options_file": str(options),
                                "output_file": str(path)} for path in paths]
            statistics = output / f"{label}-statistics.jsonl"
            config["statistics_file"] = str(statistics)
            config_path = first["config"].with_name(label + ".json")
            save(config_path, config)
            trials[label] = (paths, successes, concurrency, statistics)
            rounds.append({"label": label, "result": paths[0], "timeout": 90,
                           "command": [prefix / folder["PATHS"]["requester"],
                                       "--config", config_path]})
        hold_input = work / "hold.input"
        hold_input.write_bytes(chat["byte_tensor_bundle"]("chat_request", json.dumps(
            {"model": first["label"], "messages": [{"role": "user", "content": "hold response"}]}
        ).encode()))
        crash_input = work / "requester-crash.input"
        crash_input.write_bytes(chat["byte_tensor_bundle"]("chat_request", json.dumps(
            {"model": second["label"], "messages": [{"role": "user", "content": "hold response"}]}
        ).encode()))
        cancelled_outputs = [output / f"cancel-{index}.output" for index in range(3)]
        cancel_config = dict(requester_base, request=dict(requester_base["request"]))
        cancel_config["request"]["workload"] = {"mode": "closed-loop", "concurrency": 3}
        cancel_config["turns"] = [{"input_file": str(hold_input), "options_file": str(options),
                                   "output_file": str(path)} for path in cancelled_outputs]
        cancel_config["statistics_file"] = str(output / "cancel-statistics.jsonl")
        cancel_path = first["config"].with_name("cancel-workload.json")
        save(cancel_path, cancel_config)
        second_config = json.loads(second["config"].read_bytes())

        def competing_workload(label, count, *, input_path=second["input"], **request_overrides):
            config = dict(second_config, request=dict(second_config["request"]))
            config["core"] = dict(second_config["core"], requester_identity=
                                  folder["BASE"] + "/" + contender_actor)
            config["grant"] = dict(second_config["grant"], requester_private_key_file=
                                   str(profile["requesterKeys"][contender_actor]))
            config["statistics_file"] = str(output / f"{label}-statistics.jsonl")
            config["request"]["workload"] = {"mode": "closed-loop", "concurrency": count}
            config["request"].update(request_overrides)
            paths = [output / f"{label}-{index}.output" for index in range(1, count + 1)]
            config["turns"] = [
                {"input_file": str(input_path), "options_file": str(options),
                 "output_file": str(path)} for path in paths]
            path = work / contender_actor / (label + ".json")
            save(path, config)
            return path, paths

        contender_path, contender_outputs = competing_workload("capacity-contender", 1)
        recovery_path, recovery_outputs = competing_workload("capacity-recovery", 2)
        partition_path, partition_outputs = competing_workload(
            "egress-partition", 1, timeout_ms=9000, ack_timeout_ms=3500)
        restored_path, restored_outputs = competing_workload("egress-restored", 1)
        crash_path, crash_outputs = competing_workload(
            "requester-crash", 2, input_path=crash_input, timeout_ms=16000, ack_timeout_ms=4500)
        crash_recovery_path, crash_recovery_outputs = competing_workload("crash-recovery", 2)
        crash_contender_config = json.loads(contender_path.read_bytes())
        crash_contender_config["core"] = requester_base["core"]
        crash_contender_config["grant"] = requester_base["grant"]
        crash_contender_output = output / "crash-contender.output"
        crash_contender_config["turns"][0]["output_file"] = str(crash_contender_output)
        crash_contender_config["statistics_file"] = str(output / "crash-contender-statistics.jsonl")
        crash_contender_path = first["config"].with_name("crash-contender.json")
        save(crash_contender_path, crash_contender_config)
        bravo_requests = caches[1]["directory"] / "model.requests"
        receipt["artifactDigests"] = {
            name: sha((prefix / folder["PATHS"][name]).read_bytes())
            for name in ("library", "requester", "provider", "controller", "authority")}
        receipt["configurationDigests"] = {
            item["label"]: sha(Path(item["command"][-1]).read_bytes()) for item in rounds}
        receipt["inputDigest"] = sha(first["input"].read_bytes())
        receipt["referenceDigest"] = sha(expected[first["label"]])
        receipt["toyBackendDelayMs"] = reply_delay_ms
        request_ids = set()

        def verify(row, _proc, log, _result):
            label = row["round"]
            paths, successes, concurrency, statistics = trials[label]
            summary, = json_rows(log, SUMMARY_ROW)
            results = json_rows(log, REQUEST_ROW)
            submissions = json_rows(log, SUBMIT_ROW)
            stats_rows = [item for item in (json.loads(line) for line in statistics.read_text().splitlines())
                          if item["type"] == "workload-request"]
            if (summary != {"mode": label, "planned": len(paths), "succeeded": successes,
                            "failed": 0, "dropped": len(paths) - successes,
                            "peakInFlight": concurrency} or len(submissions) != successes or
                    len(results) != len(paths) or len(stats_rows) != len(paths)):
                raise RuntimeError(f"incomplete {label} workload receipt: {summary!r}")
            indices = {item["requestIndex"]: item for item in results}
            if set(indices) != set(range(1, len(paths) + 1)):
                raise RuntimeError("workload omitted or duplicated a turn")
            for index, path in enumerate(paths, 1):
                item = indices[index]
                if index <= successes:
                    request_id = item["requestId"]
                    if (request_id in request_ids or item["status"] != "executed" or
                            not item["responseStatus"] or path.read_bytes() != expected[first["label"]]):
                        raise RuntimeError("incorrect result or reused native request identity")
                    request_ids.add(request_id)
                elif item["status"] != "dropped" or path.exists() or "requestId" in item:
                    raise RuntimeError("locally dropped work reached native execution")
            row["workload"] = summary
            row["turns"] = results

        def cancel_active(_ndn, start, _processes):
            child, log = start("user", "cancel-workload", [
                prefix / folder["PATHS"]["requester"], "--config", cancel_path])
            requests = caches[0]["directory"] / "model.requests"
            deadline = time.monotonic() + 25
            while True:
                results = json_rows(log, REQUEST_ROW)
                if (results and requests.exists() and
                        requests.read_text().splitlines().count("hold response") == 2):
                    break
                if child.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError("expected two active requests and one lease rejection")
                time.sleep(0.01)
            rejected, = results
            if (rejected["status"] != "failed"
                    or rejected.get("errorCode") != "NATIVE_EXECUTION_LEASE_REJECTED"
                    or rejected.get("boundary") != "execution-lease"
                    or not rejected.get("error", "").endswith(" LEASE_CAPACITY_REJECTED")):
                raise RuntimeError(f"active Provider leases did not reject the extra request: {rejected}")
            contender, contender_log = start(contender_actor, "capacity-contender", [
                prefix / folder["PATHS"]["requester"], "--config", contender_path])
            contender_code = contender.wait(timeout=20)
            contender_result, = json_rows(contender_log, REQUEST_ROW)
            if (contender_code != 1 or contender_result["status"] != "failed" or
                    contender_result.get("errorCode") != "NATIVE_EXECUTION_LEASE_REJECTED" or
                    contender_result.get("boundary") != "execution-lease" or
                    not contender_result.get("error", "").endswith(" LEASE_CAPACITY_REJECTED") or
                    any(path.exists() for path in contender_outputs) or bravo_requests.exists()):
                raise RuntimeError(f"shared capacity did not reject the other model: {contender_result}")
            child.send_signal(signal.SIGTERM)
            code = child.wait(timeout=8)
            submitted = json_rows(log, SUBMIT_ROW)
            history = log.read_text()
            if (code != 1 or "NATIVE_WORKLOAD_INTERRUPTED" not in history or
                    len(submitted) != 3 or any(path.exists() for path in cancelled_outputs)):
                raise RuntimeError("interrupted workload published a result or submitted new work")
            cancelled = [row["requestId"] for row in submitted
                         if row["requestId"] != rejected["requestId"]]
            all_ids = {*cancelled, rejected["requestId"], contender_result["requestId"]}
            if len(all_ids) != 4 or all_ids & request_ids:
                raise RuntimeError("the capacity case reused a request identity")
            holder_identity = requester_base["core"]["requester_identity"]
            contender_identity = folder["BASE"] + "/" + contender_actor
            if (f"NDNSF_CERT_SELECTION role=user identity={holder_identity} " not in history or
                    f"NDNSF_CERT_SELECTION role=user identity={contender_identity} " not in
                    contender_log.read_text()):
                raise RuntimeError("capacity competition did not use both native requester identities")
            for request_id in cancelled:
                if (f"NDNSF_DI_NATIVE_CANCELLATION_RECEIPT requestId={request_id} "
                        "expected=1 fenced=1 drained=1") not in history:
                    raise RuntimeError("missing Provider cancellation confirmation for " + request_id)
            pids = [int(pid) for pid in (caches[0]["directory"] / "model.pids").read_text().splitlines()]
            if any(Path(f"/proc/{pid}").exists() for pid in pids):
                raise RuntimeError("cancelled workload left a running sidecar")
            recovery, recovery_log = start(contender_actor, "capacity-recovery", [
                prefix / folder["PATHS"]["requester"], "--config", recovery_path])
            recovered_code = recovery.wait(timeout=15)
            recovered = json_rows(recovery_log, REQUEST_ROW)
            recovered_ids = {row["requestId"] for row in recovered}
            if (recovered_code != 0 or len(recovered) != 2 or len(recovered_ids) != 2 or
                    recovered_ids & (request_ids | all_ids) or
                    any(row["status"] != "executed" or not row["responseStatus"]
                        for row in recovered) or
                    any(path.read_bytes() != expected[second["label"]] for path in recovery_outputs) or
                    bravo_requests.read_text().splitlines() != [chat["PROMPT"]] * 2):
                raise RuntimeError(f"Provider capacity was not reusable after cancellation: {recovered}")
            provider_lines = (output / "provider.log").read_text().splitlines()
            for denied in (rejected, contender_result):
                if any(f"stage=LEASE_ACTIVATION_DONE requestId={denied['requestId']} " in line
                       for line in provider_lines):
                    raise RuntimeError("capacity-rejected request activated a Provider lease")
            require_simultaneous_leases(provider_lines, recovered_ids)
            request_ids.update(recovered_ids)
            receipt["leaseCapacity"] = {
                "rejected": rejected, "competingModelRejected": contender_result,
                "requesterIdentities": {"holder": holder_identity, "contender": contender_identity},
                "recovered": recovered, "simultaneouslyActiveAfterRecovery": len(recovered_ids),
                "configurationDigests": {
                    "guard": sha(cancel_path.read_bytes()),
                    "contender": sha(contender_path.read_bytes()),
                    "recovery": sha(recovery_path.read_bytes())}}
            receipt["interruption"] = {
                "exit": code, "submittedRequestIds": cancelled, "confirmedProviderDrains": len(cancelled),
                "partialOutputs": 0, "configurationDigest": sha(cancel_path.read_bytes())}

        def partition_active(ndn, start):
            receipt["boundary"] = "provider-egress-partition"
            backend_calls_before = len(bravo_requests.read_text().splitlines())
            requester, log = start(contender_actor, "egress-partition", [
                prefix / folder["PATHS"]["requester"], "--config", partition_path])
            node = ndn.net[profile["actors"]["provider"]]
            code, fault = observe_provider_egress_partition(node, requester, bravo_requests,
                                                            backend_calls_before)
            receipt["egressPartition"] = fault
            result, = json_rows(log, REQUEST_ROW)
            request_id = result["requestId"]
            fault["failedRequest"] = result
            provider_log = (output / "provider.log").read_text()
            if (code != 1 or result.get("status") != "failed" or result.get("responseStatus") or
                    result.get("errorCode") != "NATIVE_REQUEST_TIMEOUT" or
                    result.get("boundary") not in {"Core", "request"} or
                    request_id in request_ids or partition_outputs[0].exists() or
                    f"stage=LEASE_ACTIVATION_DONE requestId={request_id} " not in provider_log or
                    f"stage=EXECUTION_COMPLETED status=observed requestId={request_id} " not in
                    provider_log):
                raise RuntimeError(f"partition did not isolate native result delivery: {result}")
            receipt["boundary"] = "provider-egress-restored"
            restored, log = start(contender_actor, "egress-restored", [
                prefix / folder["PATHS"]["requester"], "--config", restored_path])
            restored_exit = restored.wait(timeout=25)
            recovered, = json_rows(log, REQUEST_ROW)
            if (restored_exit != 0 or not recovered.get("responseStatus") or
                    recovered.get("status") != "executed" or
                    recovered["requestId"] in {*request_ids, request_id} or
                    restored_outputs[0].read_bytes() != expected[second["label"]] or
                    len(bravo_requests.read_text().splitlines()) != backend_calls_before + 2):
                raise RuntimeError(f"Provider did not recover after removing the partition: {recovered}")
            request_ids.add(recovered["requestId"])
            fault.update(recoveredRequest=recovered,
                         configurationDigests={"failed": sha(partition_path.read_bytes()),
                                               "restored": sha(restored_path.read_bytes())},
                         partialOutputs=0)

        def crash_active(start):
            receipt["boundary"] = "requester-crash"
            provider_path = output / "provider.log"
            requester_bin = prefix / folder["PATHS"]["requester"]
            history_size = len(bravo_requests.read_text().splitlines())
            requester, log = start(contender_actor, "requester-crash", [
                requester_bin, "--config", crash_path])
            started_by = time.monotonic() + 12
            while bravo_requests.read_text().splitlines()[history_size:] != ["hold response"] * 2:
                if requester.poll() is not None or time.monotonic() >= started_by:
                    raise RuntimeError("requester crash did not reach two active backend requests")
                time.sleep(0.02)
            submitted = json_rows(log, SUBMIT_ROW)
            ids = {item["requestId"] for item in submitted}
            provider_log = provider_path.read_text()
            if (len(submitted) != 2 or len(ids) != 2 or request_ids & ids or
                    any(f"stage=LEASE_ACTIVATION_DONE requestId={request_id} " not in provider_log
                        for request_id in ids)):
                raise RuntimeError("requester crash lacks native admission evidence")
            pids_path = caches[1]["directory"] / "model.pids"
            sidecars = [int(pid) for pid in pids_path.read_text().splitlines()[-2:]]
            if len(set(sidecars)) != 2 or not all(Path(f"/proc/{pid}").exists() for pid in sidecars):
                raise RuntimeError("requester crash lacks two independently active backend children")
            requester.send_signal(signal.SIGKILL)
            killed = requester.wait(timeout=5)
            proof = receipt["requesterCrash"] = {
                "exit": killed, "requestIds": sorted(ids), "sidecars": sidecars,
                "configurationDigests": {"crash": sha(crash_path.read_bytes()),
                                         "contender": sha(crash_contender_path.read_bytes()),
                                         "restored": sha(crash_recovery_path.read_bytes())}}
            if killed != -signal.SIGKILL or any(path.exists() for path in crash_outputs):
                raise RuntimeError("requester crash produced an unexpected exit or result")

            contender, log = start("user", "crash-contender", [
                requester_bin, "--config", crash_contender_path])
            contender_exit = contender.wait(timeout=15)
            declined, = json_rows(log, REQUEST_ROW)
            proof["beforeExpiry"] = declined
            if (contender_exit != 1 or declined.get("errorCode") != "NATIVE_EXECUTION_LEASE_REJECTED"
                    or declined.get("boundary") != "execution-lease"
                    or not declined.get("error", "").endswith(" LEASE_CAPACITY_REJECTED")
                    or crash_contender_output.exists()):
                raise RuntimeError(f"abandoned active leases did not preserve capacity: {declined}")

            receipt["boundary"] = "requester-crash-lease-expiry"
            expiry_check = time.monotonic() + 19
            while True:
                provider_log = provider_path.read_text()
                failures = [line for line in provider_log.splitlines()
                            if "stage=TERMINAL status=failed" in line
                            and any(f"requestId={request_id} " in line for request_id in ids)]
                if (len(failures) == 2 and
                        all(not Path(f"/proc/{pid}").exists() for pid in sidecars)):
                    break
                if time.monotonic() >= expiry_check:
                    raise RuntimeError("abandoned execution held a lease or sidecar past its horizon")
                time.sleep(0.05)
            proof["providerTerminals"] = failures
            expiry_markers = (
                "reason=DI_EXECUTION_CANCELLED_OR_EXPIRED",
                "reason=DI_PROTECTED_GRANT_REJECTED: content key lease is unavailable or expired; "
                "reason=GRANT_EXPIRED",
            )
            if (any(not line.endswith(expiry_markers) for line in failures)
                    or any(sum(f"requestId={request_id} " in line for line in failures) != 1
                           for request_id in ids)
                    or any(path.exists() for path in crash_outputs) or
                    any(f"stage=EXECUTION_COMPLETED status=observed requestId={request_id} "
                        in provider_log for request_id in ids)):
                raise RuntimeError("abandoned execution published or terminated at the wrong boundary")

            receipt["boundary"] = "requester-crash-recovery"
            recovery, log = start(contender_actor, "crash-recovery", [
                requester_bin, "--config", crash_recovery_path])
            recovery_exit = recovery.wait(timeout=20)
            recovered = json_rows(log, REQUEST_ROW)
            recovered_ids = {item["requestId"] for item in recovered}
            if (recovery_exit != 0 or len(recovered) != 2 or len(recovered_ids) != 2 or
                    recovered_ids & (request_ids | ids | {declined["requestId"]}) or
                    any(item["status"] != "executed" or not item["responseStatus"]
                        for item in recovered) or
                    any(path.read_bytes() != expected[second["label"]]
                        for path in crash_recovery_outputs)):
                raise RuntimeError(f"Provider capacity did not recover after requester crash: {recovered}")
            require_simultaneous_leases(provider_path.read_text().splitlines(), recovered_ids)
            request_ids.update(recovered_ids)
            proof.update(recovered=recovered, simultaneouslyActiveAfterRecovery=len(recovered_ids),
                         partialOutputs=0)

        def exercise_faults(ndn, start, processes):
            cancel_active(ndn, start, processes)
            partition_active(ndn, start)
            crash_active(start)

        startup = [(actor, marker, profile["commands"][actor], 60) for actor, marker in [
            ("controller", "ServiceController started"),
            ("authority", "NATIVE_GRANT_AUTHORITY_READY"),
            ("provider", "NDNSF_DI_NATIVE_PROVIDER_READY")]]
        old_argv = sys.argv
        sys.argv = old_argv[:1]
        try:
            folder["run_minindn_sessions"](
                argparse.ArgumentParser(), output, work, profile["environments"], receipt,
                actors=profile["actors"], topology=folder["TOPOLOGY"], startup=startup,
                rounds=rounds, wait_marker=wait_marker, verify=verify,
                cancel=exercise_faults, cancel_after_rounds=len(rounds),
                nfd_face_permanent=True)
        finally:
            sys.argv = old_argv
        expected_exits = {"cancel-workload": 1, "capacity-contender": 1, "egress-partition": 1,
                          "requester-crash": -signal.SIGKILL, "crash-contender": 1}
        if any(row["forced"] or row["exit"] != expected_exits.get(row["actor"], 0)
               for row in receipt["cleanup"]):
            raise RuntimeError("unexpected process cleanup")
        provider_log = (output / "provider.log").read_text()
        for request_id in request_ids:
            if f"stage=EXECUTION_COMPLETED status=observed requestId={request_id} " not in provider_log:
                raise RuntimeError("missing Provider execution for " + request_id)
        receipt.update(status="PASS", boundary="complete")
    finally:
        save(output / "result.json", receipt)
    print(f"NDNSF_DI_NATIVE_TRACER_WORKLOAD_TOY_OK evidence={output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
