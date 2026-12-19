from __future__ import annotations

from dataclasses import replace
import json
from pathlib import Path
import sys
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "NDNSF-DistributedInference"))

from ndnsf_distributed_inference.sdk.placement import (  # noqa: E402
    DeviceResourceSnapshot,
    DeviceTopologyProfile,
    ExecutionDisposition,
    ProviderOfferV3,
    ProviderPlanningViewV3,
    ResidencyProofV3,
    ResidencyTierV3,
    canonical_bytes,
    decode_placement_wire,
)


MODEL = "sha256:" + "1" * 64
GRAPH = "sha256:" + "2" * 64


def offer(*, disposition=ExecutionDisposition.ACCEPT_IF_EXACT_REUSE,
          status=True, preparation=False, devices=(), residency=True):
    topology = DeviceTopologyProfile("p0", devices, "cpu")
    proof = ()
    if residency:
        proof = (ResidencyProofV3(
            artifact_digest="sha256:" + "3" * 64, role="stage0", rank=0,
            tier=ResidencyTierV3.DISK, device_set=(), boot_epoch="boot-0001",
            process_epoch="process-0001", topology_digest=topology.digest()),)
    return ProviderOfferV3(
        request_id="request-1", attempt=1, service="/LLM/Qwen",
        provider="p0", model_digest=MODEL, graph_digest=GRAPH, status=status,
        execution_disposition=disposition, preparation_accepted=preparation,
        topology=topology, resources=tuple(DeviceResourceSnapshot(
            d, 0, 0, topology_digest=topology.digest()) for d in devices),
        residency=proof, accepted_roles=("stage0",), backends=("cpu",),
        boot_epoch="boot-0001", captured_at_ms=10, expires_at_ms=100,
        signer_key_id="signed-key", signature="signed")


class Spec170PlacementV3Test(unittest.TestCase):
    def test_exact_reuse_is_positive_but_preparation_false(self):
        value = offer()
        self.assertTrue(value.status)
        self.assertFalse(value.preparation_accepted)
        self.assertFalse(value.ack_reservation)
        self.assertIsInstance(
            ProviderPlanningViewV3.from_offer(value), ProviderPlanningViewV3)

    def test_preparation_and_reject_tuples(self):
        prepared = offer(
            disposition=ExecutionDisposition.ACCEPT_WITH_PREPARATION,
            preparation=True, residency=False)
        rejected = offer(
            disposition=ExecutionDisposition.REJECT, status=False,
            preparation=False, residency=False)
        self.assertTrue(prepared.status)
        self.assertFalse(rejected.status)
        with self.assertRaises(ValueError):
            ProviderPlanningViewV3.from_offer(rejected)

    def test_contradictory_tuple_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "disposition tuple"):
            offer(preparation=True)
        with self.assertRaisesRegex(ValueError, "disposition tuple"):
            offer(disposition=ExecutionDisposition.REJECT, status=False,
                  preparation=True, residency=False)

    def test_zero_one_many_devices_are_truthful(self):
        for devices in ((), ("cuda:0",), ("cuda:0", "cuda:1")):
            value = offer(devices=devices, residency=False,
                          disposition=ExecutionDisposition.ACCEPT_WITH_PREPARATION,
                          preparation=True)
            self.assertEqual(tuple(value.topology.devices), devices)

    def test_canonical_v3_round_trip_and_dispatch(self):
        value = offer()
        decoded = decode_placement_wire(value.to_bytes())
        self.assertEqual(decoded.digest(), value.digest())
        self.assertEqual(decoded.to_bytes(), value.to_bytes())
        with self.assertRaisesRegex(ValueError, "unknown placement schema"):
            decode_placement_wire(b'{"schema":"DI_PLACEMENT_V3_OLD"}')

    def test_resident_memory_offer_preserves_signed_wire(self):
        legacy = offer()
        self.assertNotIn(b'resident_device_memory_mb', legacy.to_bytes())
        self.assertNotIn(b'capabilities', legacy.to_bytes())
        proof = replace(legacy.residency[0], resident_device_memory_mb=6743)
        observed = replace(legacy, residency=(proof,),
                           capabilities=("gguf-resident-device-memory-v1",))
        decoded = ProviderOfferV3.from_bytes(observed.to_bytes())
        self.assertEqual(decoded.to_bytes(), observed.to_bytes())
        self.assertEqual(decoded.digest(), observed.digest())
        for invalid in (True, None, -1, 1 << 64, 3.5):
            wire = json.loads(observed.to_bytes())
            wire["residency"][0]["resident_device_memory_mb"] = invalid
            with self.assertRaisesRegex(ValueError, "resident device memory"):
                ProviderOfferV3.from_bytes(canonical_bytes(wire))

    def test_exact_resident_warm_device_headroom_round_trips(self):
        legacy = offer(devices=("cuda:0",))
        proof = replace(legacy.residency[0], backend="gguf-strata-folder-cuda",
                        tier=ResidencyTierV3.GPU, device_set=("cuda:0",),
                        residency_class="LOADED_RUNTIME", resident_warm_device_memory_mb=1024)
        observed = replace(legacy, residency=(proof,),
                           backends=("gguf-strata-folder-cuda",),
                           capabilities=("gguf-resident-warm-device-memory-v1",))
        decoded = ProviderOfferV3.from_bytes(observed.to_bytes())
        self.assertEqual(decoded.to_bytes(), observed.to_bytes())
        for invalid in (True, None, 0, -1, 1 << 64, 3.5):
            wire = json.loads(observed.to_bytes())
            wire["residency"][0]["resident_warm_device_memory_mb"] = invalid
            with self.assertRaisesRegex(ValueError, "resident.*device memory"):
                ProviderOfferV3.from_bytes(canonical_bytes(wire))

    def test_resident_host_private_bytes_round_trip_and_validation(self):
        base = offer(devices=("cuda:0",))
        self.assertNotIn(b"resident_host_private_bytes", base.to_bytes())
        proof = replace(base.residency[0], backend="gguf-strata-folder-cuda",
                        tier=ResidencyTierV3.GPU, device_set=("cuda:0",),
                        residency_class="LOADED_RUNTIME", resident_warm_device_memory_mb=1024)
        warm_without_host = replace(base, residency=(proof,))
        self.assertNotIn(b"resident_host_private_bytes", warm_without_host.to_bytes())
        observed = replace(
            base, residency=(replace(
                proof, resident_host_private_bytes=(1 << 32) + 1),),
            backends=("gguf-strata-folder-cuda",),
            capabilities=("gguf-resident-warm-device-memory-v1",))
        decoded = ProviderOfferV3.from_bytes(observed.to_bytes())
        self.assertEqual(decoded.to_bytes(), observed.to_bytes())
        self.assertEqual(decoded.digest(), observed.digest())
        for invalid in (None, True, 0, -1, 1 << 64, 3.5):
            wire = json.loads(observed.to_bytes())
            wire["residency"][0]["resident_host_private_bytes"] = invalid
            with self.assertRaises(ValueError):
                ProviderOfferV3.from_bytes(canonical_bytes(wire))
        wire = json.loads(observed.to_bytes())
        del wire["residency"][0]["resident_warm_device_memory_mb"]
        with self.assertRaises(ValueError):
            ProviderOfferV3.from_bytes(canonical_bytes(wire))


if __name__ == "__main__":
    unittest.main()
