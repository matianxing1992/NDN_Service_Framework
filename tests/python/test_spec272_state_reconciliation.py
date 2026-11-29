"""The C8 DeepSeek oracle rejects an unaccounted declared state slot.

Audit AUD-d4e3b845 found that the strict tensor oracle compared the reference
tensor list against the capture, so a state slot both of them omitted passed.
The oracle now derives the complete declared state set from the catalog prepared
state contract (state inputs, successors and splitter projections), classifies
each tensor's state role and reconciles declaration, reference and capture epoch
by epoch. This suite drives that reconciliation through the oracle's
synthetic-census probe: the counterexample is a receipt in which the reference
list and the capture list both lose the same declared slot, and the oracle must
fail on it.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
ORACLE = Path(os.environ.get("NDNSF_MULTITURN_ORACLE_BINARY") or
              ROOT / "build/examples/multiturn-oracle")
CATALOG = ROOT / "tests/fixtures/spec272/generated/catalog-full.json"
ROLE = "/deepseek/toy/pipeline/full"
SCHEMA = "spec272-deepseek-state-reconciliation-probe/1"
PASS_MARKER = "SPEC272_CPP_DEEPSEEK_STATE_RECONCILIATION_PASS"
FAIL_MARKER = "SPEC272_CPP_DEEPSEEK_STATE_RECONCILIATION_FAIL"


def census_epoch(round_index, role, reference, capture, epoch_index=0):
    return {"round": round_index, "role": role, "epoch": epoch_index,
            "reference": [{"name": name, "class": classification}
                          for name, classification in reference],
            "capture": [{"name": name, "class": classification}
                        for name, classification in capture]}


@unittest.skipUnless(ORACLE.is_file(), "requires the multiturn-oracle build product")
class StateReconciliationProbeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.catalog = json.loads(CATALOG.read_text(encoding="utf-8"))
        cls.owned, cls.successors = cls.full_contract()
        cls.boundaries = ["role1.epoch_input.h", "role1.epoch_input.pre_mix"]
        cls.observed = ["role0.layer1.window_cursor", "role0.layer2.window_cursor",
                        "role0.layer3.window_cursor", "role1.layer5.window_cursor",
                        "role1.layer6.window_cursor", "role1.layer7.window_cursor"]

    @classmethod
    def full_contract(cls, role=ROLE):
        inputs = cls.catalog["state_inputs"][role]
        outputs = cls.catalog["state_outputs"][role]
        owned, successors = [], {}
        for slot, names in inputs.items():
            assert len(names) == 1
            input_name = names[0]
            output_name = outputs[slot][0]
            assert output_name == input_name + ".next"
            owned.append(input_name)
            successors[input_name] = output_name
        assert set(successors) == set(owned)
        return owned, successors

    def setUp(self):
        self._temporary = tempfile.TemporaryDirectory()
        self.root = Path(self._temporary.name)

    def tearDown(self):
        self._temporary.cleanup()

    # -- census construction -------------------------------------------------

    def full_probe(self):
        return {"schema": SCHEMA,
                "catalog": {"state_inputs": self.catalog["state_inputs"],
                            "state_outputs": self.catalog["state_outputs"]},
                "roles": [ROLE],
                "declarations": {"boundary": {ROLE: list(self.boundaries)}},
                "epochs": [self.full_epoch()]}

    def full_epoch(self):
        reference = [(name, "owned") for name in self.owned]
        reference += [(name, "epoch-boundary") for name in self.boundaries]
        reference += [(name, "observed-undeclared") for name in self.observed]
        capture = [(name, "owned") for name in self.owned]
        capture += [(name, "epoch-boundary") for name in self.boundaries]
        capture += [(name, "observed-undeclared") for name in self.observed]
        return census_epoch(0, ROLE, reference, capture)

    def split_roles(self):
        inputs = self.catalog["state_inputs"][ROLE]
        outputs = self.catalog["state_outputs"][ROLE]
        role0, role1 = {}, {}
        for slot, names in inputs.items():
            layer = int(slot[len("layer"):].split(".")[0])
            (role0 if layer < 4 else role1)[slot] = names
        return {"state_inputs": {"role0": role0, "role1": role1},
                "state_outputs": {
                    "role0": {slot: outputs[slot] for slot in role0},
                    "role1": {slot: outputs[slot] for slot in role1}}}

    def two_role_probe(self, sealed_captured=True, sealed_class="sealed-boundary"):
        catalog = self.split_roles()
        role0_owned = [names[0] for names in catalog["state_inputs"]["role0"].values()]
        role1_owned = [names[0] for names in catalog["state_inputs"]["role1"].values()]
        role0_cursors = [name for name in self.observed if name.startswith("role0.")]
        role1_cursors = [name for name in self.observed if name.startswith("role1.")]
        sealed = "role1.engram_tail.epoch"
        role0_reference = [(name, "owned") for name in role0_owned]
        role0_reference += [(name, "epoch-boundary") for name in self.boundaries]
        role0_reference += [(name, "observed-undeclared") for name in role0_cursors]
        role0_capture = [(name, "owned") for name in role0_owned]
        role0_capture += [(name, "epoch-boundary") for name in self.boundaries]
        role0_capture += [(name, "observed-undeclared") for name in role0_cursors]
        if sealed_captured:
            role0_capture.append((sealed, sealed_class))
        role1_reference = [(name, "owned") for name in role1_owned]
        role1_reference.append(("role0.engram_tail", "shared-tail"))
        role1_reference += [(name, "observed-undeclared") for name in role1_cursors]
        role1_capture = [(name, "owned") for name in role1_owned]
        role1_capture += [(name, "observed-undeclared") for name in role1_cursors]
        return {"schema": SCHEMA,
                "catalog": catalog,
                "roles": ["role0", "role1"],
                "declarations": {"boundary": {"role0": list(self.boundaries)},
                                 "sealed": {"role0": [sealed]}},
                "epochs": [census_epoch(0, "role0", role0_reference, role0_capture),
                           census_epoch(0, "role1", role1_reference, role1_capture)]}

    # -- probe execution -----------------------------------------------------

    def run_probe(self, receipt):
        path = self.root / "census.json"
        path.write_text(json.dumps(receipt), encoding="utf-8")
        return subprocess.run(
            [str(ORACLE), "--deepseek-state-reconciliation-probe", str(path)],
            capture_output=True, text=True, timeout=120)

    def probe_receipt(self, receipt):
        result = self.run_probe(receipt)
        marker, separator, payload = result.stdout.strip().partition(" ")
        self.assertTrue(separator, result.stderr)
        return result, marker, json.loads(payload)

    # -- the declared full set is reconciled in both directions --------------

    def test_declared_state_contract_is_complete(self):
        result, marker, receipt = self.probe_receipt(self.full_probe())
        self.assertEqual(result.returncode, 0, receipt)
        self.assertEqual(marker, PASS_MARKER)
        self.assertEqual(receipt["status"], "PASS")
        self.assertEqual(receipt["epochs"], 1)
        self.assertEqual(len(receipt["coverage"]), 1)
        self.assertEqual(receipt["declared"]["owned"], len(self.owned))
        self.assertEqual(receipt["matched"]["owned"], len(self.owned))
        self.assertEqual(receipt["declared"]["epochBoundary"], len(self.boundaries))
        self.assertEqual(receipt["matched"]["epochBoundary"], len(self.boundaries))
        self.assertEqual(receipt["reference"]["observedUndeclared"], len(self.observed))
        self.assertEqual(receipt["capture"]["observedUndeclared"], len(self.observed))

    def test_both_sources_missing_the_same_declared_slot_fails(self):
        probe = self.full_probe()
        victim = self.owned[5]
        for source in ("reference", "capture"):
            probe["epochs"][0][source] = [
                entry for entry in probe["epochs"][0][source]
                if entry["name"] != victim]
        result, marker, receipt = self.probe_receipt(probe)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(marker, FAIL_MARKER)
        self.assertEqual(receipt["status"], "FAIL")
        self.assertIn("unaccounted-declared-state:" + victim, receipt["failures"])

    def test_reference_missing_declared_slot_fails(self):
        probe = self.full_probe()
        victim = self.owned[0]
        probe["epochs"][0]["reference"] = [
            entry for entry in probe["epochs"][0]["reference"]
            if entry["name"] != victim]
        result, marker, receipt = self.probe_receipt(probe)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(marker, FAIL_MARKER)
        self.assertIn("reference-missing-state:" + victim, receipt["failures"])

    def test_capture_missing_declared_slot_fails(self):
        probe = self.full_probe()
        victim = self.owned[-1]
        probe["epochs"][0]["capture"] = [
            entry for entry in probe["epochs"][0]["capture"]
            if entry["name"] != victim]
        result, marker, receipt = self.probe_receipt(probe)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(marker, FAIL_MARKER)
        self.assertIn("capture-missing-state:" + victim, receipt["failures"])

    def test_state_role_classification_mismatch_fails(self):
        probe = self.full_probe()
        victim = self.owned[3]
        for entry in probe["epochs"][0]["reference"]:
            if entry["name"] == victim:
                entry["class"] = "shared-tail"
        result, marker, receipt = self.probe_receipt(probe)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(marker, FAIL_MARKER)
        self.assertIn("state-classification-mismatch:" + victim + ":reference=shared-tail",
                      receipt["failures"])

    def test_capture_only_observation_fails(self):
        probe = self.full_probe()
        probe["epochs"][0]["capture"].append(
            {"name": "role0.layer7.diagnostic", "class": "observed-undeclared"})
        result, marker, receipt = self.probe_receipt(probe)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(marker, FAIL_MARKER)
        self.assertIn("unaccounted-capture-observation:role0.layer7.diagnostic",
                      receipt["failures"])

    # -- multi-role classification: shared tail, sealed and crossing boundary --

    def test_two_role_census_passes_with_shared_tail_and_sealed_boundary(self):
        result, marker, receipt = self.probe_receipt(self.two_role_probe())
        self.assertEqual(result.returncode, 0, receipt)
        self.assertEqual(marker, PASS_MARKER)
        self.assertEqual(receipt["declared"]["owned"], len(self.owned))
        self.assertEqual(receipt["matched"]["owned"], len(self.owned))
        self.assertEqual(receipt["reference"]["sharedTail"], 1)
        self.assertEqual(receipt["capture"]["sealedBoundary"], 1)
        self.assertEqual(receipt["matched"]["epochBoundary"], len(self.boundaries))
        self.assertEqual(receipt["sealedBoundaryUncaptured"], 0)

    def test_sealed_boundary_projection_may_be_uncaptured(self):
        # The sealed epoch projection of the shared tail has no independent
        # reference tensor; the owned tail state is still reconciled, so an
        # uncaptured projection is recorded rather than treated as a lost slot.
        result, marker, receipt = self.probe_receipt(
            self.two_role_probe(sealed_captured=False))
        self.assertEqual(result.returncode, 0, receipt)
        self.assertEqual(marker, PASS_MARKER)
        self.assertEqual(receipt["sealedBoundaryUncaptured"], 1)

    def test_sealed_boundary_wrong_classification_fails(self):
        result, marker, receipt = self.probe_receipt(
            self.two_role_probe(sealed_class="owned"))
        self.assertEqual(result.returncode, 1)
        self.assertEqual(marker, FAIL_MARKER)
        self.assertIn("state-classification-mismatch:role1.engram_tail.epoch:"
                      "capture=owned", receipt["failures"])

    def test_shared_tail_must_not_be_captured_by_the_downstream_role(self):
        probe = self.two_role_probe()
        probe["epochs"][1]["capture"].append(
            {"name": "role0.engram_tail", "class": "owned"})
        result, marker, receipt = self.probe_receipt(probe)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(marker, FAIL_MARKER)
        self.assertIn("state-classification-mismatch:role0.engram_tail:capture=owned",
                      receipt["failures"])

    def test_two_role_both_sources_missing_declared_slot_fails(self):
        probe = self.two_role_probe()
        victim = "role1.layer7.window_kv"
        for source in ("reference", "capture"):
            probe["epochs"][1][source] = [
                entry for entry in probe["epochs"][1][source]
                if entry["name"] != victim]
        result, marker, receipt = self.probe_receipt(probe)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(marker, FAIL_MARKER)
        self.assertIn("unaccounted-declared-state:" + victim, receipt["failures"])


if __name__ == "__main__":
    unittest.main()
