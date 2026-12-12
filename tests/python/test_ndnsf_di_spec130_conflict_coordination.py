#!/usr/bin/env python3

from copy import deepcopy
from dataclasses import replace
import hashlib
import hmac
import json
import os
from pathlib import Path
import runpy
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
if os.environ.get("NDNSF_PREFER_INSTALLED_NATIVE") != "1":
    sys.path.insert(0, str(ROOT / "NDNSF-DistributedInference"))

from ndnsf_distributed_inference.core import (
    AtomicReservationBook, AuthorityEpoch, CanonicalResourceKey, ConflictAdmissionCoordinator,
    RequestAttempt, ResourceClaim, ResourceDeclaration,
    issue_permit_envelope, verify_permit_envelope,
)
from ndnsf_distributed_inference.deployment import JournaledConflictAdmissionCoordinator


def key(provider="/p1", boot="boot-1", rid="gpu0", domain="gpu"):
    return CanonicalResourceKey(provider, boot, "accelerator", rid, domain,
                                "slot", "v1")


def declaration(resource, capacity=1, exclusive=True, sequence=1):
    return ResourceDeclaration(resource, capacity, exclusive, sequence)


def request(name, claims, deadline=1000, attempt=1, capability="DIConflictAdmissionV1"):
    return RequestAttempt(f"/{name}", name, attempt, deadline, tuple(claims),
                          capability=capability)


def binding(req, resource, reservation="r1", quantity=1):
    return {resource.stable_id: {
        "request_identity": req.identity,
        "provider_boot_epoch": resource.provider_boot_epoch,
        "reservation_id": reservation,
        "quantity": quantity,
        "live": True,
    }}


class Spec130ConflictCoordinationTest(unittest.TestCase):
    def setUp(self):
        self.authority = AuthorityEpoch("/di/conflicts", "/controller", 1, "cboot-1")

    def coordinator(self, resources):
        value = ConflictAdmissionCoordinator(self.authority, max_permit_ms=100)
        value.register_declarations([declaration(item) for item in resources])
        return value

    def test_disjoint_requests_grant_together_and_overlap_serializes(self):
        a, b = key(rid="gpu0"), key(rid="gpu1")
        coord = self.coordinator((a, b))
        r1 = request("r1", (ResourceClaim(a),))
        r2 = request("r2", (ResourceClaim(b),))
        coord.submit(r1, now=1); coord.submit(r2, now=1)
        permits = coord.grant_next(self.authority, now=2, permit_ms=50)
        self.assertEqual({p.request.identity for p in permits}, {r1.identity, r2.identity})

        coord.release(permits[0].permit_id, now=3, reason="DONE")
        coord.release(permits[1].permit_id, now=3, reason="DONE")
        same1 = request("same1", (ResourceClaim(a),))
        same2 = request("same2", (ResourceClaim(a),))
        coord.submit(same1, now=4); coord.submit(same2, now=4)
        first = coord.grant_next(self.authority, now=5, permit_ms=50)
        self.assertEqual(len(first), 1)
        self.assertEqual(first[0].request.identity, same1.identity)
        self.assertEqual(coord.grant_next(self.authority, now=6, permit_ms=50), ())
        coord.release(first[0].permit_id, now=7, reason="DONE")
        self.assertEqual(len(coord.grant_next(self.authority, now=8, permit_ms=50)), 1)

    def test_cycle_breaks_by_stable_whole_request_order(self):
        a, b, c = key(rid="a"), key(rid="b"), key(rid="c")
        coord = self.coordinator((a, b, c))
        requests = (
            request("r1", (ResourceClaim(a), ResourceClaim(b))),
            request("r2", (ResourceClaim(b), ResourceClaim(c))),
            request("r3", (ResourceClaim(c), ResourceClaim(a))),
        )
        for item in requests:
            coord.submit(item, now=1)
        permits = coord.grant_next(self.authority, now=2, permit_ms=50)
        self.assertEqual(len(permits), 1)
        self.assertEqual(permits[0].request.identity, requests[0].identity)

    def test_waiting_whole_request_does_not_block_disjoint_work(self):
        a, b = key(rid="a"), key(rid="b")
        coord = self.coordinator((a, b))
        holding = request("holding", (ResourceClaim(a),))
        waiting = request("waiting", (ResourceClaim(a), ResourceClaim(b)))
        disjoint = request("disjoint", (ResourceClaim(b),))
        coord.submit(holding, now=1)
        first, = coord.grant_next(self.authority, now=1, permit_ms=50)
        coord.submit(waiting, now=2)
        coord.submit(disjoint, now=3)
        second, = coord.grant_next(self.authority, now=3, permit_ms=50)
        self.assertEqual(second.request.identity, disjoint.identity)
        self.assertEqual(coord.grant_next(self.authority, now=4, permit_ms=50), ())
        coord.release(first.permit_id, now=5, reason="DONE")
        self.assertEqual(coord.grant_next(self.authority, now=5, permit_ms=50), ())
        coord.release(second.permit_id, now=6, reason="DONE")
        third, = coord.grant_next(self.authority, now=6, permit_ms=50)
        self.assertEqual(third.request.identity, waiting.identity)

    def test_changed_declaration_cannot_admit_obsolete_queued_claim(self):
        a, b = key(rid="a"), key(rid="b")
        coord = self.coordinator((a, b))
        coord.register_declarations([declaration(a, capacity=2, sequence=2)])
        obsolete = request("obsolete", (ResourceClaim(a, quantity=2),))
        disjoint = request("disjoint", (ResourceClaim(b),))
        coord.submit(obsolete, now=1)
        coord.register_declarations([declaration(a, sequence=3)])
        coord.submit(disjoint, now=2)
        permit, = coord.grant_next(self.authority, now=2, permit_ms=50)
        self.assertEqual(permit.request.identity, disjoint.identity)

    def test_activation_requires_complete_attempt_bound_live_bindings(self):
        a, b = key(provider="/p1", rid="a"), key(provider="/p2", rid="b")
        coord = self.coordinator((a, b))
        req = request("r", (ResourceClaim(a), ResourceClaim(b)))
        coord.submit(req, now=1)
        permit = coord.grant_next(self.authority, now=2, permit_ms=50)[0]
        with self.assertRaisesRegex(RuntimeError, "partial"):
            coord.activate(permit.permit_id, binding(req, a), now=3)
        bindings = binding(req, a)
        bindings.update(binding(req, b, reservation="r2"))
        self.assertEqual(coord.activate(permit.permit_id, bindings, now=3).state, "ACTIVE")
        coord.release(permit.permit_id, now=4, reason="DONE")
        coord.assert_safe()

    def test_provider_declaration_rejects_weakening_alias_and_stale_update(self):
        a = key()
        coord = self.coordinator((a,))
        weak = request("weak", (ResourceClaim(a, exclusive=False),))
        with self.assertRaisesRegex(RuntimeError, "weaken"):
            coord.submit(weak, now=1)
        alias = CanonicalResourceKey(a.provider_identity, a.provider_boot_epoch,
                                     a.resource_class, a.resource_id,
                                     a.exclusivity_domain, a.capacity_unit, "v2")
        with self.assertRaisesRegex(ValueError, "aliased"):
            coord.register_declarations([declaration(alias, sequence=2)])
        changed = ResourceDeclaration(a, 2, True, 1)
        with self.assertRaisesRegex(RuntimeError, "stale"):
            coord.register_declarations([changed])

    def test_capability_authority_and_cleanup_only_fail_closed(self):
        a = key(); coord = self.coordinator((a,))
        with self.assertRaisesRegex(RuntimeError, "capability"):
            coord.submit(request("old", (ResourceClaim(a),), capability="legacy"), now=1)
        good = request("good", (ResourceClaim(a),)); coord.submit(good, now=1)
        stale = AuthorityEpoch(self.authority.scope, self.authority.authority_identity,
                               2, "other")
        with self.assertRaisesRegex(RuntimeError, "authority"):
            coord.grant_next(stale, now=2, permit_ms=10)
        coord.set_available(False, cleanup_only=True, now=2)
        with self.assertRaisesRegex(RuntimeError, "unavailable"):
            coord.grant_next(self.authority, now=3, permit_ms=10)

    def test_equal_expiry_is_half_open_and_cannot_resurrect(self):
        a = key(); coord = self.coordinator((a,))
        req = request("r", (ResourceClaim(a),), deadline=20)
        coord.submit(req, now=1)
        permit = coord.grant_next(self.authority, now=2, permit_ms=8)[0]
        coord.activate(permit.permit_id, binding(req, a), now=3)
        self.assertEqual(coord.expire(now=10), 1)
        self.assertEqual(permit.state, "RELEASED")
        with self.assertRaisesRegex(RuntimeError, "not activatable"):
            coord.activate(permit.permit_id, binding(req, a), now=10)
        interval = coord.ownership_intervals()[0]
        self.assertEqual((interval["start"], interval["end"]), (3, 10))

    def test_snapshot_restore_rejects_gap_tamper_and_preserves_idempotency(self):
        a = key(); coord = self.coordinator((a,))
        req = request("r", (ResourceClaim(a),)); coord.submit(req, now=1)
        coord.grant_next(self.authority, now=2, permit_ms=10)
        restored = ConflictAdmissionCoordinator.restore(coord.snapshot())
        self.assertEqual(restored.submit(req, now=3), "GRANTED")
        broken = deepcopy(coord.snapshot())
        broken["events"][1]["sequence"] = 9
        with self.assertRaisesRegex(RuntimeError, "gap"):
            ConflictAdmissionCoordinator.restore(broken)
        tampered = deepcopy(coord.snapshot())
        tampered["events"][0]["subject_digest"] = "bad"
        with self.assertRaisesRegex(RuntimeError, "digest"):
            ConflictAdmissionCoordinator.restore(tampered)

    def test_authority_rotation_requires_drain_and_fences_old_epoch(self):
        a = key(); coord = self.coordinator((a,))
        req = request("r", (ResourceClaim(a),)); coord.submit(req, now=1)
        permit = coord.grant_next(self.authority, now=2, permit_ms=10)[0]
        newer = AuthorityEpoch(self.authority.scope, "/controller", 2, "cboot-2")
        with self.assertRaisesRegex(RuntimeError, "live"):
            coord.rotate_authority(newer, now=3)
        coord.release(permit.permit_id, now=4, reason="DRAIN")
        coord.rotate_authority(newer, now=5)
        with self.assertRaisesRegex(RuntimeError, "authority"):
            coord.grant_next(self.authority, now=6, permit_ms=10)

    def test_atomic_reservation_book_supplies_attempt_bound_resource_binding(self):
        resource = key()
        book = AtomicReservationBook("/p1", "boot-1", capacity=1,
                                     per_requester_limit=1, per_service_limit=1,
                                     max_lease_ms=50, committed_lease_ms=100)
        lease = book.reserve(requester="/r", service="/svc", request_id="r",
                             attempt=1, units=1, now_ms=1, requested_lease_ms=20,
                             authorized=True, signature="sig",
                             canonical_resource_id=resource.stable_id,
                             resource_sequence=1)
        reservation_id = lease.fields["reservationId"]
        value = book.reservation_binding(reservation_id, now_ms=2)
        self.assertEqual(value["request_identity"], ("/r", "r", 1))
        self.assertEqual(value["canonical_resource_id"], resource.stable_id)
        req = request("r", (ResourceClaim(resource),))
        coord = self.coordinator((resource,)); coord.submit(req, now=1)
        permit = coord.grant_next(self.authority, now=2, permit_ms=20)[0]
        coord.activate(permit.permit_id, {resource.stable_id: value}, now=3)
        book.release(reservation_id, reason="BEFORE_RETRY")
        self.assertFalse(book.reservation_binding(reservation_id, now_ms=4)["live"])

    def test_journal_restore_fences_competing_and_live_replacement_authority(self):
        class Journal:
            def __init__(self): self.values = []
            def records(self): return list(self.values)
            def append(self, kind, payload):
                self.values.append({"kind": kind, "payload": deepcopy(payload)})

        resource = key(); journal = Journal()
        wrapped = JournaledConflictAdmissionCoordinator(self.coordinator((resource,)), journal)
        req = request("r", (ResourceClaim(resource),))
        wrapped.submit(req, now=1)
        permit = wrapped.grant_next(self.authority, now=2, permit_ms=10)[0]
        restored = JournaledConflictAdmissionCoordinator(
            ConflictAdmissionCoordinator(self.authority), journal)
        self.assertEqual(restored.permits[0].permit_id, permit.permit_id)
        competing = AuthorityEpoch(self.authority.scope, "/other", 1, "other-boot")
        with self.assertRaisesRegex(RuntimeError, "competing"):
            JournaledConflictAdmissionCoordinator(
                ConflictAdmissionCoordinator(competing), journal)
        newer = AuthorityEpoch(self.authority.scope, "/controller", 2, "cboot-2")
        with self.assertRaisesRegex(RuntimeError, "live"):
            JournaledConflictAdmissionCoordinator(
                ConflictAdmissionCoordinator(newer), journal)

    def test_conflict_evidence_contains_no_input_key_or_assignment_plaintext(self):
        resource = key(); coord = self.coordinator((resource,))
        req = request("opaque", (ResourceClaim(resource),))
        coord.submit(req, now=1); coord.grant_next(self.authority, now=2, permit_ms=10)
        encoded = str(coord.snapshot()).lower()
        for forbidden in ("inputkey", "symmetric_key", "assignmentplaintext",
                          "modelreference", "payload"):
            self.assertNotIn(forbidden, encoded)

    def test_provider_ledger_reconstructs_half_open_ownership_and_rejects_tamper(self):
        resource = key()
        book = AtomicReservationBook("/p1", "boot-1", capacity=1,
                                     per_requester_limit=1, per_service_limit=1,
                                     max_lease_ms=50, committed_lease_ms=50)
        lease = book.reserve(requester="/r", service="/s", request_id="r",
                             attempt=1, units=1, now_ms=10,
                             requested_lease_ms=20, authorized=True,
                             signature="sig", canonical_resource_id=resource.stable_id,
                             resource_sequence=1)
        rid = lease.fields["reservationId"]
        book.commit(rid, now_ms=12); book.release(rid, reason="DONE", now_ms=15)
        interval = book.ownership_intervals()[0]
        self.assertEqual((interval["start_ms"], interval["end_ms"]), (10, 15))
        self.assertTrue(interval["half_open"])
        snapshot = book.snapshot()
        restored = AtomicReservationBook("/p1", "boot-1", capacity=1,
                                         per_requester_limit=1, per_service_limit=1,
                                         max_lease_ms=50, committed_lease_ms=50)
        restored.restore(snapshot, now_ms=16)
        self.assertEqual(restored.ownership_intervals(), book.ownership_intervals())
        broken = deepcopy(snapshot); broken["ledger_events"][0]["digest"] = "bad"
        with self.assertRaisesRegex(ValueError, "ledger"):
            restored.restore(broken, now_ms=16)

    def test_signed_permit_is_request_epoch_target_and_expiry_bound(self):
        a, b = key(provider="/p1", rid="a"), key(provider="/p2", rid="b")
        coord = self.coordinator((a, b))
        req = request("r-é", (ResourceClaim(a), ResourceClaim(b)), deadline=100)
        coord.submit(req, now=10)
        permit = coord.grant_next(self.authority, now=11, permit_ms=20)[0]
        envelope = issue_permit_envelope(permit, b"test-key")
        body = dict(envelope)
        signature = body.pop("signature")
        legacy_signature = hmac.new(b"test-key", json.dumps(
            body, sort_keys=True, separators=(",", ":")).encode(), hashlib.sha256).hexdigest()
        self.assertEqual(signature, legacy_signature)
        result = verify_permit_envelope(
            envelope, b"test-key", expected_authority=self.authority,
            expected_request_identity=req.identity, expected_resource=a, now=12)
        self.assertEqual(result["permitId"], permit.permit_id)
        tampered = deepcopy(envelope); tampered["requestId"] = "other"
        with self.assertRaises(PermissionError):
            verify_permit_envelope(
                tampered, b"test-key", expected_authority=self.authority,
                expected_request_identity=req.identity, expected_resource=a, now=12)
        with self.assertRaisesRegex(RuntimeError, "target"):
            verify_permit_envelope(
                envelope, b"test-key", expected_authority=self.authority,
                expected_request_identity=req.identity,
                expected_resource=key(provider="/p3", rid="c"), now=12)
        with self.assertRaisesRegex(RuntimeError, "target"):
            verify_permit_envelope(
                envelope, b"test-key", expected_authority=self.authority,
                expected_request_identity=req.identity,
                expected_resource=replace(a, provider_boot_epoch="previous-boot"), now=12)
        with self.assertRaisesRegex(RuntimeError, "authority epoch"):
            verify_permit_envelope(
                envelope, b"test-key", expected_authority=replace(self.authority, epoch=2),
                expected_request_identity=req.identity, expected_resource=a, now=12)
        with self.assertRaisesRegex(RuntimeError, "request binding"):
            verify_permit_envelope(
                envelope, b"test-key", expected_authority=self.authority,
                expected_request_identity=(req.requester_identity, req.request_id, 2),
                expected_resource=a, now=12)
        with self.assertRaisesRegex(RuntimeError, "not live"):
            verify_permit_envelope(
                envelope, b"test-key", expected_authority=self.authority,
                expected_request_identity=req.identity, expected_resource=a, now=31)

    def test_only_the_authenticated_owner_can_release_an_active_permit(self):
        resource = key()
        coord = self.coordinator((resource,))
        owner = request("owner", (ResourceClaim(resource),))
        coord.submit(owner, now=1)
        permit, = coord.grant_next(self.authority, now=2, permit_ms=50)
        coord.activate(permit.permit_id, binding(owner, resource), now=3)
        self.assertFalse(coord.release(permit.permit_id, now=4, reason="DONE",
                                       requester_identity="/other"))
        self.assertEqual(permit.state, "ACTIVE")
        self.assertTrue(coord.release(permit.permit_id, now=5, reason="DONE",
                                      requester_identity=owner.requester_identity))
        self.assertEqual(permit.state, "RELEASED")

    def test_provider_launcher_gates_core_echo_on_a_signed_reservation(self):
        launcher = runpy.run_path(str(
            ROOT / "Experiments/NDNSF_DI_ConcurrentFaultBoundaries_Minindn.py"))
        owner = "/spec130/requester/A"
        resource = launcher["resource_key"]("A")
        authority = AuthorityEpoch("/spec130/conflicts", "/spec130/authority-a", 1,
                                   "authority-boot-a")
        now = int(time.time() * 1000)
        controller = ConflictAdmissionCoordinator(authority, max_permit_ms=5000)
        controller.register_declarations([declaration(resource)], logical_time=now)
        controller.submit(RequestAttempt(owner, "operation", 1, now + 5000,
                                         (ResourceClaim(resource),)), now=now)
        permit, = controller.grant_next(authority, now=now, permit_ms=5000)
        envelope = issue_permit_envelope(permit, launcher["PERMIT_KEY"])
        probe = mock.Mock()
        service = launcher["WORK_SERVICE"]

        def exchange():
            ack_service, ack = probe.set_ack_context_handler.call_args.args
            self.assertEqual(ack_service, service)
            intent = {"requesterIdentity": owner, "requestId": "operation",
                      "attempt": "1", "claimProviders": "A"}
            caps = {}
            context = {"request_capabilities": caps, "deployment_intent": intent}
            self.assertEqual(ack(context, b"").message, "DI_RESERVATION_REQUIRED")
            caps["DIReservationSelectionV1"] = "required"
            self.assertEqual(ack(context, b"").message, "DI_CONFLICT_ADMISSION_REQUIRED")
            caps["DIConflictAdmissionV1"] = "required"
            intent["conflictPermit"] = json.dumps(dict(envelope, signature="invalid"))
            denied = ack(context, b"")
            self.assertFalse(denied.status)
            self.assertIn("DI_CONFLICT_ADMISSION_REJECTED", denied.message)
            self.assertFalse(denied.reservation_lease)
            intent["conflictPermit"] = json.dumps(envelope)
            granted = ack(context, b"")
            self.assertTrue(granted.status, granted.message)
            lease = granted.reservation_lease
            self.assertEqual(lease["conflictPermitId"], permit.permit_id)
            self.assertEqual(lease["canonicalResourceId"], resource.stable_id)
            _, decide = probe.set_r1_selection_decision_handler.call_args.args
            receipt = decide({"decision": "SELECTED", "reservationId": lease["reservationId"]})
            self.assertEqual(receipt["state"], "COMMITTED")
            work_service, execute = probe.add_handler.call_args.args
            self.assertEqual(work_service, service)
            self.assertEqual(execute(b"input"), b"SPEC130:input")
            _, release = probe.set_r1_reservation_terminal_handler.call_args.args
            release(lease["reservationId"], "LOCAL_COMPLETE")

        probe.start_background.side_effect = exchange
        node = launcher["provider_node"]
        with tempfile.TemporaryDirectory() as folder:
            args = SimpleNamespace(provider_id="A", provider_boot="1", mode="centralized",
                                   journal_root=Path(folder), status=Path(folder) / "status.json")
            with mock.patch("ndnsf.ServiceProvider", return_value=probe), mock.patch.dict(
                    node.__globals__, {"stop_flag": lambda: {"stop": True}}):
                self.assertEqual(node(args), 0)
            status = json.loads(args.status.read_text())
            self.assertEqual(status["liveUnits"], 0)
            self.assertEqual(status["executions"], 1)
            self.assertEqual(status["releaseCounters"]["LOCAL_COMPLETE"], 1)
            self.assertEqual(len(status["reservations"]), 1)
            probe.stop.assert_called_once()
            self.assertEqual(status["staleRejections"], [])

            def replay():
                _, ack = probe.set_ack_context_handler.call_args.args
                intent = {"requesterIdentity": owner, "requestId": "operation",
                          "attempt": "1", "claimProviders": "A"}
                caps = {"DIReservationSelectionV1": "required", "DIConflictAdmissionV1": "required"}
                for item in (dict(envelope, signature="invalid"), envelope):
                    intent["conflictPermit"] = json.dumps(item)
                    rejected = ack({"request_capabilities": caps, "deployment_intent": intent}, b"")
                    self.assertFalse(rejected.status)
                    self.assertFalse(rejected.reservation_lease)

            args.provider_boot = "2"
            probe.start_background.side_effect = replay
            with mock.patch("ndnsf.ServiceProvider", return_value=probe), mock.patch.dict(
                    node.__globals__, {"stop_flag": lambda: {"stop": True}}):
                self.assertEqual(node(args), 0)
            restarted = json.loads(args.status.read_text())
            self.assertEqual(restarted["executions"], 0)
            self.assertEqual(restarted["liveUnits"], 0)
            rejection, = restarted["staleRejections"]
            self.assertEqual(rejection["permitId"], permit.permit_id)
            self.assertEqual(rejection["previousBoot"], status["bootEpoch"])
            self.assertNotEqual(status["bootEpoch"], restarted["bootEpoch"])

    def test_authority_launcher_uses_authenticated_context_for_acquire_and_release(self):
        launcher = runpy.run_path(str(ROOT / "Experiments/NDNSF_DI_ConcurrentFaultBoundaries_Minindn.py"))
        owner = "/spec130/requester/A"
        other = "/spec130/requester/B"
        replies = []

        class LocalProvider:
            def __init__(self, **_kwargs):
                pass

            def add_context_handler(self, _service, handler):
                self.handler = handler

            def start_background(self):
                def invoke(identity, document):
                    result = self.handler({"requesterIdentity": identity}, json.dumps(document).encode())
                    return json.loads(result)

                acquire = {"operation": "ACQUIRE", "requesterIdentity": owner,
                           "requestId": "r1", "attempt": 1, "claimProviders": ["A"],
                           "absoluteDeadline": int(time.time() * 1000) + 5000}
                replies.append(invoke(other, acquire))
                granted = invoke(owner, acquire)
                replies.append(granted)
                if granted.get("admitted"):
                    release = {"operation": "RELEASE", "permitId": granted["permit"]["permitId"]}
                    replies.append(invoke(other, release))
                    replies.append(invoke(owner, release))

            def stop(self):
                pass

        authority_node = launcher["authority_node"]
        with tempfile.TemporaryDirectory() as directory:
            args = SimpleNamespace(authority_id="/spec130/authority-a",
                                   authority_boot="authority-boot-a", response_delay_ms=0,
                                   bad_signing_key=False, status=Path(directory) / "authority.json")
            with mock.patch("ndnsf.ServiceProvider", LocalProvider), mock.patch.dict(
                    authority_node.__globals__, {"stop_flag": lambda: {"stop": True}}):
                self.assertEqual(authority_node(args), 0)

        self.assertFalse(replies[0]["admitted"])
        self.assertIn("requester binding mismatch", replies[0]["error"])
        self.assertTrue(replies[1]["admitted"])
        self.assertEqual(replies[2:], [{"released": False}, {"released": True}])


if __name__ == "__main__":
    unittest.main()
