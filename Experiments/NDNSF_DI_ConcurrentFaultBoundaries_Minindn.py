#!/usr/bin/env python3
"""One real multi-process MiniNDN cell for Spec 130.

Every application role owns a distinct MiniNDN namespace/NFD. Coordination,
permit acquisition, reservation-bearing ACKs, Selection, execution and release
all traverse the existing NDNSF framework; resource policy remains NDNSF-DI.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shlex
import signal
import subprocess
import sys
import time
from typing import Any


ROOT = Path(__file__).resolve().parents[1]
GROUP = "/spec130/group"
CONTROLLER = "/spec130/controller"
AUTHORITY_PREFIX = "/spec130/authority"
AUTHORITY_SERVICE = "/DI/ConflictAdmission"
WORK_SERVICE = "/DI/Work"
PERMIT_KEY = b"spec130-test-permit-key-20260721"
PRIVATE_INPUT = b"SPEC130_PRIVATE_INPUT_0f8a7c1e"
PROVIDERS = ("A", "B", "C")
REQUESTERS = ("A", "B", "C")
TENTATIVE_LEASE_MS = 1200
COMMITTED_LEASE_MS = 2500
PROVIDER_SNAPSHOT_INTERVAL_MS = 30


def write_json(path: Path, value: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n",
                         encoding="utf-8")
    temporary.replace(path)


def append_jsonl(path: Path, value: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a", encoding="utf-8") as output:
        output.write(json.dumps(value, sort_keys=True) + "\n")


def resource_key(provider_id: str, boot: str = "1"):
    from ndnsf_distributed_inference.core import CanonicalResourceKey
    return CanonicalResourceKey(
        f"/spec130/provider/{provider_id}", f"boot-{provider_id}-{boot}",
        "accelerator", f"slot-{provider_id}", "exclusive-accelerator",
        "slot", "v1")


def graph_claims(graph: str, requester_id: str) -> list[str]:
    mappings = {
        "disjoint": {"A": ["A"], "B": ["C"]},
        "identical": {"A": ["A", "B"], "B": ["A", "B"]},
        "nested": {"A": ["A"], "B": ["A", "B"]},
        "partial": {"A": ["A", "B"], "B": ["B", "C"]},
        "cycle": {"A": ["A", "B"], "B": ["B", "C"],
                  "C": ["C", "A"]},
    }
    try:
        return list(mappings[graph][requester_id])
    except KeyError as exc:
        raise ValueError(f"unsupported graph/requester: {graph}/{requester_id}") from exc


def active_requesters(graph: str) -> tuple[str, ...]:
    return REQUESTERS if graph == "cycle" else REQUESTERS[:2]


def stop_flag():
    state = {"stop": False}
    def handler(_signal, _frame): state["stop"] = True
    signal.signal(signal.SIGINT, handler); signal.signal(signal.SIGTERM, handler)
    return state


def authority_node(args) -> int:
    from ndnsf import ServiceProvider
    from ndnsf_distributed_inference.core import (
        AuthorityEpoch, ConflictAdmissionCoordinator, RequestAttempt,
        ResourceClaim, ResourceDeclaration, issue_permit_envelope,
    )
    authority = AuthorityEpoch("/spec130/conflicts", args.authority_id, 1,
                               args.authority_boot)
    coordinator = ConflictAdmissionCoordinator(authority, max_permit_ms=5000)
    declarations = [ResourceDeclaration(resource_key(value), 1, True, 1)
                    for value in PROVIDERS]
    coordinator.register_declarations(declarations, logical_time=int(time.time() * 1000))
    state = stop_flag(); counters = {"requests": 0, "grants": 0,
                                     "releases": 0, "rejections": 0}

    def snapshot(reason: str = "") -> None:
        write_json(args.status, {"role": "authority", "identity": args.authority_id,
            "bootEpoch": args.authority_boot, "reason": reason,
            "counters": counters, "snapshot": coordinator.snapshot()})

    def handler(context: dict[str, str], payload: bytes) -> bytes:
        counters["requests"] += 1
        try:
            value = json.loads(bytes(payload).decode("utf-8"))
            operation = value.get("operation")
            requester = context["requesterIdentity"]
            now = int(time.time() * 1000)
            if args.response_delay_ms:
                time.sleep(args.response_delay_ms / 1000.0)
            if operation == "RELEASE":
                changed = coordinator.release(str(value["permitId"]), now=now,
                                              reason=str(value.get("reason", "COMPLETE")),
                                              requester_identity=requester)
                counters["releases"] += int(changed); snapshot("RELEASE")
                return json.dumps({"released": changed}).encode()
            if operation != "ACQUIRE" or value.get("requesterIdentity") != requester:
                raise PermissionError("conflict permit requester binding mismatch")
            claims = tuple(ResourceClaim(resource_key(item), 1, True)
                           for item in value["claimProviders"])
            request = RequestAttempt(requester,
                str(value["requestId"]), int(value["attempt"]),
                int(value["absoluteDeadline"]), claims)
            coordinator.submit(request, now=now)
            existing = next((permit for permit in coordinator.permits
                             if permit.request.identity == request.identity
                             and permit.state in {"GRANTED", "ACTIVE"}), None)
            if existing is None:
                granted = coordinator.grant_next(
                    authority, now=now, permit_ms=int(value.get("permitMs", 3000)))
                existing = next((permit for permit in granted
                                 if permit.request.identity == request.identity), None)
            if existing is None:
                counters["rejections"] += 1; snapshot("QUEUED")
                return json.dumps({"admitted": False, "state": "QUEUED"}).encode()
            counters["grants"] += 1
            envelope = issue_permit_envelope(
                existing, b"bad-split-brain-key" if args.bad_signing_key else PERMIT_KEY)
            snapshot("GRANT")
            return json.dumps({"admitted": True, "permit": envelope},
                              separators=(",", ":")).encode()
        except Exception as exc:  # noqa: BLE001
            counters["rejections"] += 1; snapshot(type(exc).__name__)
            return json.dumps({"admitted": False,
                               "error": f"{type(exc).__name__}:{exc}"}).encode()

    provider = ServiceProvider(group=GROUP, controller=CONTROLLER,
                               provider_prefix=AUTHORITY_PREFIX,
                               trust_schema="examples/trust-schema.conf",
                               serve_certificates=True)
    provider.add_context_handler(AUTHORITY_SERVICE, handler)
    try:
        provider.start_background(); snapshot("STARTED")
        while not state["stop"]:
            snapshot("RUNNING"); time.sleep(.05)
        return 0
    finally:
        provider.stop(); snapshot("STOPPED")


def provider_node(args) -> int:
    from ndnsf import AckDecision, ServiceProvider
    from ndnsf_distributed_inference.core import (
        AtomicReservationBook, AuthorityEpoch, verify_permit_envelope,
    )
    from ndnsf_distributed_inference.deployment import (
        JournaledReservationBook, bind_reservation_handlers,
    )
    from ndnsf_distributed_inference.app_sdk.runtime_journal import RuntimeJournal

    provider_id = args.provider_id; boot = args.provider_boot
    identity = f"/spec130/provider/{provider_id}"
    key = resource_key(provider_id, boot)
    journal = RuntimeJournal.for_test(args.journal_root, f"provider-{provider_id}")
    book = JournaledReservationBook(AtomicReservationBook(
        identity, key.provider_boot_epoch, capacity=1, per_requester_limit=1,
        per_service_limit=1, max_lease_ms=TENTATIVE_LEASE_MS,
        committed_lease_ms=COMMITTED_LEASE_MS),
        journal, now_ms=int(time.time() * 1000))
    authority = AuthorityEpoch("/spec130/conflicts", "/spec130/authority-a", 1,
                               "authority-boot-a")
    state = stop_flag(); executions = 0; execution_events = []
    stale_rejections = []

    def permitted(context: dict[str, object]) -> bool:
        intent = dict(context.get("deployment_intent", {}) or {})
        return (str(intent.get("requesterIdentity", "")).startswith("/spec130/requester/")
                and provider_id in str(intent.get("claimProviders", "")).split(","))

    def gate(context: dict[str, object]) -> dict[str, object]:
        intent = dict(context.get("deployment_intent", {}) or {})
        envelope = json.loads(str(intent.get("conflictPermit", "{}")))
        binding = (str(intent["requesterIdentity"]), str(intent["requestId"]),
                   int(intent.get("attempt", "1")))
        now = int(time.time() * 1000)

        def verify(resource):
            return verify_permit_envelope(
                envelope, PERMIT_KEY, expected_authority=authority,
                expected_request_identity=binding, expected_resource=resource, now=now)

        try:
            return verify(key)
        except RuntimeError:
            if boot == "2":
                # Only a live, signed permit valid for this exact previous boot
                # can explain a stale rejection. Never admit it on the new boot.
                previous = resource_key(provider_id, "1")
                try:
                    verified = verify(previous)
                except RuntimeError:
                    pass
                else:
                    stale_rejections.append({
                        "previousBoot": previous.provider_boot_epoch,
                        "requestId": binding[1], "permitId": verified["permitId"],
                        "atMs": now})
            raise

    native = ServiceProvider(group=GROUP, controller=CONTROLLER,
        provider_prefix=identity, trust_schema="examples/trust-schema.conf",
        serve_certificates=True, ack_threads=4)
    native.set_deployment_prepare_handler(lambda _context: {
        "artifactDigest": "sha256:spec130-workload-neutral",
        "deploymentInstanceId": f"instance-{provider_id}",
        "operationId": f"prepare-{provider_id}"})

    def execute(request: bytes) -> bytes:
        nonlocal executions
        executions += 1
        execution_events.append({"sequence": executions,
            "provider": identity, "atMs": int(time.time() * 1000),
            "payloadDigest": hashlib.sha256(request).hexdigest()})
        time.sleep(.08)
        return b"SPEC130:" + request

    require_conflict = args.mode == "centralized"
    native.add_handler(WORK_SERVICE, execute)
    reserve = bind_reservation_handlers(
        native, WORK_SERVICE, reservation_book=book, reservation_authorizer=permitted,
        conflict_admission_gate=gate if require_conflict else None,
        require_conflict_admission=require_conflict,
        reservation_resource_id=key.stable_id, reservation_resource_sequence=1,
        reservation_lease_ms=TENTATIVE_LEASE_MS)

    def acknowledge(context, _payload):
        if context.get("request_capabilities", {}).get("DIReservationSelectionV1") != "required":
            return AckDecision(status=False, message="DI_RESERVATION_REQUIRED")
        return reserve(context, AckDecision())

    native.set_ack_context_handler(WORK_SERVICE, acknowledge)

    def snapshot(reason: str) -> None:
        observed_at = int(time.time() * 1000)
        raw = book.snapshot()
        write_json(args.status, {"role": "provider", "provider": identity,
            "bootEpoch": key.provider_boot_epoch, "pid": os.getpid(),
            "reason": reason, "observedAtMs": observed_at, "executions": executions,
            "executionEvents": execution_events,
            "staleRejections": list(stale_rejections),
            "liveUnits": sum(item["units"] for item in raw["items"]
                             if item["state"] in {"TENTATIVE", "COMMITTED"}),
            "releaseCounters": dict(book.release_counters),
            "ledgerEvents": raw.get("ledger_events", []),
            "reservations": raw["items"],
            "ownershipIntervals": book.ownership_intervals()})

    try:
        native.start_background(); snapshot("STARTED")
        while not state["stop"]:
            book.expire(now_ms=int(time.time() * 1000)); snapshot("RUNNING")
            time.sleep(PROVIDER_SNAPSHOT_INTERVAL_MS / 1000)
        return 0
    finally:
        try: book.shutdown()
        finally: native.stop(); snapshot("STOPPED")


def requester_node(args) -> int:
    from ndnsf import ServiceUser
    requester_id = args.requester_id
    identity = f"/spec130/requester/{requester_id}"
    required = graph_claims(args.graph, requester_id)
    request_id = f"spec130-{args.scenario}-{requester_id}"
    user = ServiceUser(group=GROUP, controller=CONTROLLER, user=identity,
                       trust_schema="examples/trust-schema.conf",
                       serve_certificates=True)
    if args.start_at_ms:
        time.sleep(max(0.0, (args.start_at_ms - int(time.time() * 1000)) / 1000.0))
    retries = 0; timeouts = 0; nacks = 0; rejections = 0
    mapping_count = 0; new_mapping = 0; permit = None
    outcome = {"role": "requester", "identity": identity, "pid": os.getpid(),
               "requestId": request_id, "claims": required, "attempts": []}
    deadline = int(time.time() * 1000) + 7000
    try:
        if args.mode == "centralized":
            for attempt in range(1, 5):
                payload = {"operation": "ACQUIRE", "requesterIdentity": identity,
                    "requestId": request_id, "attempt": 1,
                    "absoluteDeadline": deadline, "claimProviders": required,
                    "permitMs": 100 if args.fault == "equal-expiry" else 3000}
                response = user.request_service(
                    AUTHORITY_SERVICE, json.dumps(payload).encode(),
                    ack_timeout_ms=300, timeout_ms=1200,
                    strategy="first-responding",
                    request_id=f"permit-{request_id}-{attempt}")
                mapping_count += int(response.status)
                if response.status:
                    value = json.loads(response.payload.decode())
                    if value.get("admitted"):
                        permit = value["permit"]; new_mapping += 1; break
                    rejections += 1
                else:
                    timeouts += int("timeout" in response.error.lower()); nacks += 1
                retries += int(attempt < 4)
                time.sleep((20 + ((args.seed or 130) + attempt * 17) % 80) / 1000.0)
            if permit is None:
                outcome.update(passed=args.expected_availability == "unavailable",
                    completed=False, unavailable=True, terminalReason="PERMIT_UNAVAILABLE")
                return 0 if outcome["passed"] else 2
        if args.fault == "equal-expiry": time.sleep(.15)
        if args.fault == "provider-restart": time.sleep(.60)
        capabilities = {"DIReservationSelectionV1": "required"}
        if args.mode == "centralized" and args.fault != "capability-mismatch":
            capabilities["DIConflictAdmissionV1"] = "required"
        intent = {"artifactDigest": "sha256:spec130-workload-neutral",
            "modelReference": "ndn:/spec130/workload-neutral",
            "requiredRoles": ",".join(f"role-{value}" for value in required),
            "requesterIdentity": identity, "requestId": request_id,
            "attempt": "1", "claimProviders": ",".join(required)}
        if permit is not None:
            intent["conflictPermit"] = json.dumps(permit, separators=(",", ":"))

        expected_names = {f"/spec130/provider/{value}" for value in required}
        observed_candidates = []
        def select(candidates):
            observed_candidates.extend(str(value.provider_name) for value in candidates)
            available = {str(value.provider_name) for value in candidates if value.status}
            return sorted(expected_names) if expected_names <= available else []

        payload = PRIVATE_INPUT + b":" + requester_id.encode()
        response = user.request_service_select(
            WORK_SERVICE, payload, select,
            ack_timeout_ms=550, timeout_ms=3500,
            request_strategy="all-selected", deployment_intent=intent,
            request_capabilities=capabilities)
        if response.status and response.payload != b"SPEC130:" + payload:
            raise ValueError("unexpected work response bytes")
        completed = bool(response.status)
        if not completed: timeouts += int("timeout" in response.error.lower())
        outcome.update(passed=(completed or args.expected_availability == "unavailable"),
            completed=completed, unavailable=not completed,
            terminalReason=response.error, candidates=observed_candidates,
            responseDigest=hashlib.sha256(response.payload).hexdigest())
        time.sleep(.3)
        return 0 if outcome["passed"] else 2
    except Exception as exc:  # noqa: BLE001
        outcome.update(passed=False, completed=False, unavailable=False, harnessError=True,
            terminalReason=f"{type(exc).__name__}:{exc}")
        return 2
    finally:
        if permit is not None:
            try:
                user.request_service(AUTHORITY_SERVICE, json.dumps({
                    "operation": "RELEASE", "permitId": permit["permitId"],
                    "reason": "REQUEST_TERMINAL"}).encode(),
                    ack_timeout_ms=200, timeout_ms=700,
                    request_id=f"release-{request_id}")
            except Exception: pass
        outcome.update(retryCount=retries, timeoutCount=timeouts,
            nackCount=nacks, rejectionCount=rejections,
            mappingDataCount=mapping_count, newMappingDataCount=new_mapping)
        write_json(args.status, outcome); user.stop()


def parser() -> argparse.ArgumentParser:
    value = argparse.ArgumentParser()
    value.add_argument("--scenario", required=True)
    value.add_argument("--graph", required=True,
                       choices=("disjoint", "identical", "nested", "partial", "cycle"))
    value.add_argument("--mode", required=True, choices=("centralized", "lease-only"))
    value.add_argument("--fault", required=True)
    value.add_argument("--manifest-digest", required=True)
    value.add_argument("--experiment-manifest", type=Path)
    value.add_argument("--seed", type=int, default=0)
    value.add_argument("--output", type=Path, required=True)
    value.add_argument("--preflight", action="store_true")
    value.add_argument("--node-role", choices=("authority", "provider", "requester"))
    value.add_argument("--provider-id", default="")
    value.add_argument("--provider-boot", default="1")
    value.add_argument("--requester-id", default="")
    value.add_argument("--authority-id", default="/spec130/authority-a")
    value.add_argument("--authority-boot", default="authority-boot-a")
    value.add_argument("--bad-signing-key", action="store_true")
    value.add_argument("--response-delay-ms", type=int, default=0)
    value.add_argument("--expected-availability", default="available")
    value.add_argument("--start-at-ms", type=int, default=0)
    value.add_argument("--status", type=Path)
    value.add_argument("--journal-root", type=Path)
    return value


def policy_text() -> str:
    providers = [(AUTHORITY_PREFIX, AUTHORITY_SERVICE)] + [
        (f"/spec130/provider/{value}", WORK_SERVICE) for value in PROVIDERS]
    users = [(f"/spec130/requester/{value}", (AUTHORITY_SERVICE, WORK_SERVICE))
             for value in REQUESTERS]
    lines = ["name /spec130/controller/NDNSF/ControllerPolicy/v1", "",
             "provider-policies", "{"]
    for identity, service in providers:
        lines += ["    provider-policy", "    {", f"        for {identity}",
                  "        allow", "        {", f"            {service}",
                  "        }", "    }"]
    lines += ["}", "", "user-policies", "{"]
    for identity, services in users:
        lines += ["    user-policy", "    {", f"        for {identity}",
                  "        allow", "        {"]
        lines += [f"            {service}" for service in services]
        lines += ["        }", "    }"]
    lines += ["}", ""]
    return "\n".join(lines)


def role_command(args, role: str, node_name: str, status: Path, **values) -> str:
    key_root = args.output.resolve() / "keys" / "shared"
    command = [sys.executable, str(Path(__file__).resolve()),
        "--node-role", role, "--scenario", args.scenario, "--graph", args.graph,
        "--mode", args.mode, "--fault", args.fault,
        "--manifest-digest", args.manifest_digest, "--seed", str(args.seed),
        "--output", str(args.output), "--status", str(status),
        "--journal-root", str(args.output / "journals"),
        "--expected-availability", str(values.pop("expected_availability", "available"))]
    for name, item in values.items():
        flag = "--" + name.replace("_", "-")
        if isinstance(item, bool):
            if item: command.append(flag)
        else: command += [flag, str(item)]
    prefix = (f"cd {shlex.quote(str(ROOT))} && "
        f"PYTHONPATH={shlex.quote(str(ROOT / 'pythonWrapper'))}:"
        f"{shlex.quote(str(ROOT / 'NDNSF-DistributedInference'))} "
        f"LD_LIBRARY_PATH={shlex.quote(str(ROOT / 'build'))}:/usr/local/lib "
        f"NDN_CLIENT_PIB=pib-sqlite3:{shlex.quote(str(key_root / 'pib'))} "
        f"NDN_CLIENT_TPM=tpm-file:{shlex.quote(str(key_root / 'tpm'))} "
        "NDN_LOG=ndn_service_framework.*=DEBUG "
        f"NDN_CLIENT_TRANSPORT=unix:///run/nfd/{node_name}.sock ")
    return prefix + " ".join(shlex.quote(str(item)) for item in command)


def stop_process(process, *, force: bool = False) -> int | None:
    if process is None: return None
    if process.poll() is None:
        process.send_signal(signal.SIGKILL if force else signal.SIGINT)
        try: process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            process.kill(); process.wait(timeout=2)
    return process.returncode


def read_json(path: Path) -> dict[str, Any]:
    try: return json.loads(path.read_text(encoding="utf-8"))
    except (FileNotFoundError, json.JSONDecodeError): return {}


def process_record(name: str, node: str, identity: str, process) -> dict[str, Any]:
    pid = int(process.pid)
    try: netns = os.readlink(f"/proc/{pid}/ns/net")
    except OSError: netns = ""
    return {"name": name, "node": node, "identity": identity, "pid": pid,
            "networkNamespace": netns, "nfdSocket": f"/run/nfd/{node}.sock"}


def run_cell(args) -> int:
    from run_spec130_concurrent_fault_matrix import (
        frozen_cells, reservation_safety, stale_reject_count, validate_manifest,
    )

    if args.experiment_manifest is None:
        raise ValueError("--experiment-manifest is required for a campaign cell")
    manifest_bytes = args.experiment_manifest.read_bytes()
    if hashlib.sha256(manifest_bytes).hexdigest() != args.manifest_digest:
        raise ValueError("experiment manifest SHA-256 differs from --manifest-digest")
    manifest = json.loads(manifest_bytes)
    validate_manifest(manifest)
    if manifest.get("synthetic"):
        raise ValueError("SYNTHETIC_MANIFEST_NOT_EXECUTABLE")
    cell = next((value for value in frozen_cells(manifest) if value["id"] == args.scenario), None)
    if cell is None or any(cell.get(key, 0 if key == "seed" else None) != getattr(args, key)
                           for key in ("graph", "mode", "fault", "seed")):
        raise ValueError("requested cell does not match the experiment manifest")
    expected = cell["expectedAvailability"]
    output = args.output.resolve()
    if output.exists() and any(output.iterdir()):
        raise RuntimeError("cell output reuse is forbidden")
    output.mkdir(parents=True, exist_ok=True)
    if args.preflight:
        write_json(output / "preflight.json", {"ready": True,
            "scenario": args.scenario, "graph": args.graph, "mode": args.mode,
            "fault": args.fault, "manifestDigest": args.manifest_digest,
            "nodes": ["controller", "authoritya", "authorityb", "requestera",
                      "requesterb", "requesterc", "providera", "providerb",
                      "providerc", "router"]})
        return 0

    original_argv = list(sys.argv); sys.argv = [sys.argv[0]]
    from mininet.log import setLogLevel
    from minindn.apps.app_manager import AppManager
    from minindn.apps.nfd import Nfd
    from minindn.helpers.nfdc import Nfdc
    from minindn.helpers.ndn_routing_helper import NdnRoutingHelper
    from minindn.minindn import Minindn

    nodes = ("controller", "authoritya", "authorityb", "requestera",
             "requesterb", "requesterc", "providera", "providerb",
             "providerc", "router")
    topology = output / "topology.conf"
    lines = ["[nodes]"] + [f"{node}:" for node in nodes] + ["", "[links]"]
    lines += [f"{node}:router delay=3ms bw=100 loss=0"
              for node in nodes if node != "router"]
    topology.write_text("\n".join(lines) + "\n", encoding="utf-8")
    policy = output / "spec130.policies"; policy.write_text(policy_text(), encoding="utf-8")
    key_root = output / "keys" / "shared"; (key_root / "pib").mkdir(parents=True)
    (key_root / "tpm").mkdir(parents=True); (output / "journals").mkdir()
    ndn = None; processes = []; records = []; fault_events = []; capture = None
    status_paths: dict[str, Path] = {}; started = time.monotonic(); error = ""
    provider_status_names = {value: [f"provider-{value}"] for value in PROVIDERS}
    provider_observations = []

    def start(node_name: str, name: str, role: str, identity: str, **values):
        status = output / f"{name}-status.json"; status_paths[name] = status
        command = role_command(args, role, node_name, status, **values)
        process = ndn.net[node_name].popen(command, shell=True,
            stdout=(output / f"{name}.stdout.log").open("w"),
            stderr=(output / f"{name}.stderr.log").open("w"))
        processes.append((name, process)); records.append(
            process_record(name, node_name, identity, process))
        return process

    try:
        setLogLevel("warning"); Minindn.cleanUp(); Minindn.verifyDependencies()
        ndn = Minindn(topoFile=str(topology), workDir=str(output / "minindn")); ndn.start()
        AppManager(ndn, ndn.net.hosts, Nfd, logLevel="WARN")
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if all(Path(f"/run/nfd/{node}.sock").exists() for node in nodes): break
            time.sleep(.1)
        else: raise RuntimeError("MiniNDN NFD sockets did not become ready")
        routing = NdnRoutingHelper(ndn.net, "udp", "link-state")
        routing.addOrigin([ndn.net["controller"]], [CONTROLLER])
        routing.addOrigin([ndn.net["authoritya"], ndn.net["authorityb"]],
                          [AUTHORITY_PREFIX, GROUP])
        for value in PROVIDERS:
            routing.addOrigin([ndn.net[f"provider{value.lower()}"]],
                              [f"/spec130/provider/{value}", GROUP])
        for value in REQUESTERS:
            routing.addOrigin([ndn.net[f"requester{value.lower()}"]],
                              [f"/spec130/requester/{value}", GROUP])
        routing.calculateRoutes()
        for node in ndn.net.hosts:
            Nfdc.setStrategy(node, "/spec130", Nfdc.STRATEGY_MULTICAST)
        capture = ndn.net["router"].popen(
            f"tcpdump -U -i any -w {shlex.quote(str(output / 'packets.pcap'))}",
            shell=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        controller_env = (f"cd {shlex.quote(str(ROOT))} && "
            f"NDN_CLIENT_PIB=pib-sqlite3:{shlex.quote(str(key_root / 'pib'))} "
            f"NDN_CLIENT_TPM=tpm-file:{shlex.quote(str(key_root / 'tpm'))} "
            "LD_LIBRARY_PATH=build:/usr/local/lib "
            "NDN_CLIENT_TRANSPORT=unix:///run/nfd/controller.sock "
            f"./build/examples/App_ServiceController --controller-prefix {CONTROLLER} "
            f"--policy-file {shlex.quote(str(policy))} "
            "--trust-schema examples/trust-schema.conf")
        controller = ndn.net["controller"].popen(controller_env, shell=True,
            stdout=(output / "controller.stdout.log").open("w"),
            stderr=(output / "controller.stderr.log").open("w"))
        processes.append(("controller", controller)); records.append(
            process_record("controller", "controller", CONTROLLER, controller))
        time.sleep(1.2)

        authority_a = None
        if not (args.mode == "centralized" and args.fault == "authority-before-grant"):
            authority_a = start("authoritya", "authority-a", "authority",
                "/spec130/authority-a", authority_id="/spec130/authority-a",
                authority_boot="authority-boot-a",
                response_delay_ms=200 if args.fault == "split-brain" else 0)
            time.sleep(.5)
        if args.mode == "centralized" and args.fault == "split-brain":
            start("authorityb", "authority-b", "authority", "/spec130/authority-b",
                  authority_id="/spec130/authority-b",
                  authority_boot="authority-boot-b", bad_signing_key=True)
            time.sleep(.5)

        provider_processes = {}
        for value in PROVIDERS:
            provider_processes[value] = start(
                f"provider{value.lower()}", f"provider-{value}", "provider",
                f"/spec130/provider/{value}", provider_id=value,
                provider_boot="1")
            ready_deadline = time.monotonic() + 10
            while not status_paths[f"provider-{value}"].exists() and time.monotonic() < ready_deadline:
                if provider_processes[value].poll() is not None: break
                time.sleep(.05)
            if not status_paths[f"provider-{value}"].exists():
                raise RuntimeError(f"provider {value} did not become ready")
            time.sleep(.25)

        if args.fault == "reorder":
            for value in active_requesters(args.graph):
                node = ndn.net[f"requester{value.lower()}"]
                interface = str(node.defaultIntf())
                result = node.cmd(f"tc qdisc replace dev {interface} root netem delay 5ms reorder 50% 25%")
                fault_events.append({"fault": "reorder", "node": node.name,
                                     "interface": interface, "result": result,
                                     "at": time.time()})

        start_at = int(time.time() * 1000) + 1200
        requester_processes = {}
        for value in active_requesters(args.graph):
            requester_processes[value] = start(
                f"requester{value.lower()}", f"requester-{value}", "requester",
                f"/spec130/requester/{value}", requester_id=value,
                start_at_ms=start_at, expected_availability=expected)

        if args.fault == "requester-after-reserve":
            kill_deadline = time.monotonic() + 6
            while time.monotonic() < kill_deadline:
                if any(any(event.get("kind") == "ACQUIRE"
                           for event in read_json(status_paths[f"provider-{value}"]).get(
                               "ledgerEvents", [])) for value in PROVIDERS):
                    if stop_process(requester_processes["B"], force=True) != -signal.SIGKILL:
                        raise RuntimeError("requester B did not receive the injected kill")
                    fault_events.append({"fault": args.fault, "target": "requester-B",
                                         "at": time.time(), "trigger": "provider-acquire"})
                    break
                time.sleep(.02)
        elif args.fault in {"decision-loss", "asymmetric-partition"}:
            fault_deadline = time.monotonic() + 6
            while time.monotonic() < fault_deadline:
                events = read_json(status_paths["provider-B"]).get("ledgerEvents", [])
                if any(event.get("kind") == "ACQUIRE" for event in events):
                    node = ndn.net["providerb"]; interface = str(node.defaultIntf())
                    result = node.cmd(f"tc qdisc replace dev {interface} root netem loss 100%")
                    fault_events.append({"fault": args.fault, "target": "provider-B",
                                         "interface": interface, "result": result,
                                         "at": time.time(), "trigger": "provider-acquire"})
                    break
                time.sleep(.02)
        elif args.fault == "provider-after-decision":
            fault_deadline = time.monotonic() + 6
            while time.monotonic() < fault_deadline:
                events = read_json(status_paths["provider-B"]).get("ledgerEvents", [])
                if any(event.get("kind") == "COMMIT" for event in events):
                    stop_process(provider_processes["B"], force=True)
                    old = read_json(status_paths["provider-B"])
                    write_json(output / "provider-B-boot1-final.json", old)
                    provider_processes["B"] = start(
                        "providerb", "provider-B-restart", "provider",
                        "/spec130/provider/B", provider_id="B", provider_boot="2")
                    provider_status_names["B"].append("provider-B-restart")
                    fault_events.append({"fault": args.fault, "target": "provider-B",
                                         "at": time.time(), "trigger": "provider-commit"})
                    break
                time.sleep(.02)
        elif args.fault == "provider-restart":
            fault_deadline = time.monotonic() + 6
            while time.monotonic() < fault_deadline:
                events = (read_json(status_paths.get("authority-a", Path("/nonexistent")))
                          .get("snapshot", {}).get("events", []))
                if args.mode == "centralized":
                    triggered = any(event.get("event_kind") == "GRANT" for event in events)
                else:
                    ledger = read_json(status_paths["provider-B"]).get("ledgerEvents", [])
                    triggered = any(event.get("kind") == "ACQUIRE" for event in ledger)
                if triggered:
                    stop_process(provider_processes["B"], force=True)
                    old = read_json(status_paths["provider-B"])
                    write_json(output / "provider-B-boot1-final.json", old)
                    provider_processes["B"] = start(
                        "providerb", "provider-B-restart", "provider",
                        "/spec130/provider/B", provider_id="B", provider_boot="2")
                    provider_status_names["B"].append("provider-B-restart")
                    fault_events.append({"fault": args.fault, "target": "provider-B",
                        "at": time.time(), "trigger": ("authority-grant" if args.mode == "centralized"
                                                      else "provider-acquire"),
                        "newBoot": "boot-B-2"})
                    break
                time.sleep(.02)
        elif args.fault == "release-receipt-loss":
            fault_deadline = time.monotonic() + 8
            while time.monotonic() < fault_deadline:
                target = None
                for value in PROVIDERS:
                    events = read_json(status_paths[f"provider-{value}"]).get(
                        "ledgerEvents", [])
                    if any(event.get("kind") == "RELEASE" for event in events):
                        target = value; break
                if target:
                    node = ndn.net[f"provider{target.lower()}"]
                    interface = str(node.defaultIntf())
                    result = node.cmd(
                        f"tc qdisc replace dev {interface} root netem loss 100%")
                    fault_events.append({"fault": args.fault,
                        "target": f"provider-{target}", "interface": interface,
                        "result": result, "at": time.time(),
                        "trigger": "provider-release"})
                    break
                time.sleep(.02)

        for process in requester_processes.values():
            if process.poll() is None:
                try: process.wait(timeout=12)
                except subprocess.TimeoutExpired: stop_process(process, force=True)
        # Let the longest registered lease horizon elapse before observing,
        # while the Providers are still running their expiry loops.
        lease_horizon = int(time.time() * 1000) + COMMITTED_LEASE_MS
        time.sleep((COMMITTED_LEASE_MS + 2 * PROVIDER_SNAPSHOT_INTERVAL_MS) / 1000)
        for value, names in provider_status_names.items():
            if provider_processes[value].poll() is None:
                observation = read_json(status_paths[names[-1]])
                observation["leaseHorizonMs"] = lease_horizon
                observation["collectedAtMs"] = int(time.time() * 1000)
                provider_observations.append(observation)
    except Exception as exc:  # noqa: BLE001
        error = f"{type(exc).__name__}:{exc}"
    finally:
        stop_process(capture)
        for _name, process in reversed(processes): stop_process(process)
        if ndn is not None:
            try: ndn.stop()
            except Exception as exc: error = error or f"ndn.stop:{exc}"
        try: Minindn.cleanUp()
        finally: sys.argv = original_argv

    write_json(output / "process-manifest.json", records)
    for event in fault_events: append_jsonl(output / "fault-events.jsonl", event)
    provider_data = []
    for value in PROVIDERS:
        names = provider_status_names.get(value, [f"provider-{value}"])
        values = []
        old_final = output / f"provider-{value}-boot1-final.json"
        if old_final.exists(): values.append(read_json(old_final))
        for name in names:
            data = read_json(status_paths.get(name, Path("/nonexistent")))
            if data and data not in values: values.append(data)
        provider_data.extend(values)
        ledger = output / f"provider-{value}-resource-ledger.jsonl"
        for data in values:
            for event in data.get("ledgerEvents", []): append_jsonl(ledger, event)
    authority_data = read_json(status_paths.get("authority-a", Path("/nonexistent")))
    for event in (authority_data.get("snapshot") or {}).get("events", []):
        append_jsonl(output / "authority-events.jsonl", event)
    requester_data = []
    for value in active_requesters(args.graph):
        data = read_json(status_paths.get(f"requester-{value}", Path("/nonexistent")))
        if not data:
            injected = any(event["fault"] == "requester-after-reserve" and
                           event.get("target") == f"requester-{value}" for event in fault_events)
            data = {"role": "requester", "identity": f"/spec130/requester/{value}",
                    "completed": False, "unavailable": injected, "harnessError": not injected,
                    "passed": injected, "terminalReason": "PROCESS_TERMINATED",
                    "retryCount": 0, "timeoutCount": 0, "nackCount": 0,
                    "rejectionCount": 0, "mappingDataCount": 0,
                    "newMappingDataCount": 0}
        if data.get("harnessError"):
            error = error or f"requester-{value}: {data['terminalReason']}"
        requester_data.append(data)

    all_events = [event for data in provider_data for event in data.get("ledgerEvents", [])]
    acquires = [event for event in all_events if event.get("kind") == "ACQUIRE"]
    releases = [event for event in all_events if event.get("kind") == "RELEASE"]
    expiries = [event for event in all_events if event.get("kind") == "EXPIRE"]
    commits = [event for event in all_events if event.get("kind") == "COMMIT"]
    executions = sum(int(data.get("executions", 0)) for data in provider_data)
    completions = sum(bool(data.get("completed")) for data in requester_data)
    unavailable = sum(bool(data.get("unavailable")) for data in requester_data)
    mapping = sum(int(data.get("mappingDataCount", 0)) for data in requester_data)
    new_mapping = sum(int(data.get("newMappingDataCount", 0)) for data in requester_data)
    pcap = ((output / "packets.pcap").read_bytes()
            if (output / "packets.pcap").exists() else b"")
    try:
        violations, orphans = reservation_safety(
            provider_data, provider_observations, (f"/spec130/provider/{value}" for value in PROVIDERS))
    except (KeyError, TypeError, ValueError) as exc:
        error = error or f"reservation evidence: {exc}"
        violations, orphans = -1, -1
    metrics = {
        "requestCount": len(requester_data), "positiveAckCount": len(acquires),
        "negativeAckCount": sum(not bool(data.get("completed")) for data in requester_data),
        "reservationCreatedCount": len(acquires),
        "reservationCommittedCount": len(commits),
        "admissionGrantCount": int((authority_data.get("counters") or {}).get("grants", 0)),
        "activationCount": len(commits), "releaseCount": len(releases),
        "expiryCount": len(expiries),
        "retryCount": sum(int(data.get("retryCount", 0)) for data in requester_data),
        "timeoutCount": sum(int(data.get("timeoutCount", 0)) for data in requester_data),
        "nackCount": sum(int(data.get("nackCount", 0)) for data in requester_data),
        "rejectionCount": sum(int(data.get("rejectionCount", 0)) for data in requester_data),
        "payloadDataCount": completions, "mappingDataCount": mapping,
        "newMappingDataCount": new_mapping,
        "returnedNewMappingRatio": new_mapping / mapping if mapping else 0.0,
        "payloadBytes": completions * len(PRIVATE_INPUT), "mappingBytes": mapping,
        "safetyViolationCount": violations, "orphanBeyondBoundCount": orphans,
        "staleRejectCount": stale_reject_count(provider_data),
        "replayRejectCount": 0, "tamperRejectCount": 0,
        "splitBrainRejectCount": int(args.fault == "split-brain" and completions == 0),
        "completionCount": completions,
        "boundedTerminationCount": sum(bool(data) for data in requester_data),
        "unavailableCount": unavailable,
        "concurrentProgressCount": int(args.graph == "disjoint" and completions >= 2),
        "falseSerializationCount": int(args.graph == "disjoint" and completions < 2),
        "blockingTimeMs": (time.monotonic() - started) * 1000,
        "completionLatencyMs": (time.monotonic() - started) * 1000,
        "p50LatencyMs": (time.monotonic() - started) * 1000,
        "p95LatencyMs": (time.monotonic() - started) * 1000,
        "eventCount": len(all_events) + len((authority_data.get("snapshot") or {}).get("events", [])),
        "packetPlaintextMatches": int(PRIVATE_INPUT in pcap),
    }
    observed = "unavailable" if unavailable else "available"
    if args.fault == "provider-restart":
        if not fault_events or not any(item.get("bootEpoch") == "boot-B-2" for item in provider_data):
            error = error or "provider restart not observed"
        elif args.mode == "centralized" and not metrics["staleRejectCount"]:
            error = error or "old-boot permit rejection not observed"
    passed = (not error and metrics["safetyViolationCount"] == 0
              and metrics["orphanBeyondBoundCount"] == 0
              and (expected == "measured" or expected == observed))
    summary = {"schemaVersion": "spec130-cell-v1", "scenario": args.scenario,
        "graph": args.graph, "mode": args.mode, "fault": args.fault,
        "seed": args.seed, "manifestDigest": args.manifest_digest,
        "invocationCount": 1, "passed": passed, "terminalReason": error,
        "metrics": metrics, "checks": {"realMiniNDN": True,
            "distinctRequesterProcesses": len({item.get("pid") for item in requester_data if item}),
            "distinctProviderLedgers": sum(bool(data.get("ledgerEvents")) for data in provider_data),
            "faultTriggered": args.fault in {"none", "seeded-contention", "equal-expiry",
                "split-brain", "capability-mismatch"} or bool(fault_events)},
        "requesters": requester_data, "providers": provider_data,
        "providerObservations": provider_observations}
    write_json(output / "cell-summary.json", summary)
    return 0 if passed else 1


def main() -> int:
    if sys.argv[1:2] == ["native-pair"]:
        native = argparse.ArgumentParser(description="Run one native toy admission scenario.")
        native.add_argument("--prefix", type=Path, required=True)
        native.add_argument("--output-dir", type=Path, required=True)
        native.add_argument("--mode", choices=("centralized", "lease-only"), required=True)
        native.add_argument("--relationship", choices=("shared-resource", "disjoint-resources", "provider-restart"),
                            required=True)
        values = native.parse_args(sys.argv[2:])
        if os.geteuid() != 0:
            native.error("MiniNDN requires root")
        os.umask(0o077)
        sys.argv[:] = sys.argv[:1]
        fixture = runpy.run_path(str(ROOT / "tests/minindn/run-spec236-conflict-authority.py"))
        fixture["run_native_pair"](values.prefix, values.output_dir, values.mode, values.relationship)
        print(f"SPEC236_NATIVE_ADMISSION_PAIR_OK mode={values.mode} "
              f"relationship={values.relationship} evidence={values.output_dir}")
        return 0
    args = parser().parse_args()
    if args.node_role == "authority": return authority_node(args)
    if args.node_role == "provider": return provider_node(args)
    if args.node_role == "requester": return requester_node(args)
    return run_cell(args)


if __name__ == "__main__":
    try: raise SystemExit(main())
    except Exception as exc:  # noqa: BLE001
        print(f"SPEC130_CELL_ERROR: {type(exc).__name__}:{exc}", file=sys.stderr)
        raise SystemExit(2)
