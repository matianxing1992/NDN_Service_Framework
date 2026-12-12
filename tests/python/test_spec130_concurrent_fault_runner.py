#!/usr/bin/env python3

from pathlib import Path
import hashlib
import json
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
MANIFEST = ROOT / "tests/fixtures/concurrent-fault-parser/manifest-v2.synthetic.json"
sys.path.insert(0, str(ROOT / "Experiments"))

from run_spec130_concurrent_fault_matrix import (
    LAUNCHER, METRIC_SCHEMA, analyze_cell, command_for, frozen_cells, load_manifest, owner_processes,
    reservation_safety, validate_live_invoker, validate_manifest, hash_spec129_evidence,
)

PROVIDERS = tuple(f"/spec130/provider/{letter}" for letter in "ABC")


def provider_snapshot(provider, *, events=None, reservations=None):
    return {"provider": provider, "bootEpoch": "boot1", "observedAtMs": 10,
            "collectedAtMs": 11, "leaseHorizonMs": 9, "reason": "RUNNING",
            "ledgerEvents": events or [], "reservations": reservations or []}


class Spec130ManifestTest(unittest.TestCase):
    def test_cell_runner_checks_selected_manifest_before_writing_output(self):
        cell = frozen_cells(load_manifest(MANIFEST))[0]
        correct_digest = hashlib.sha256(MANIFEST.read_bytes()).hexdigest()
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "unused"
            for digest, failure in (("0" * 64, "SHA-256 differs"),
                                    (correct_digest, "SYNTHETIC_MANIFEST_NOT_EXECUTABLE")):
                invocation = command_for(cell, output, MANIFEST, digest)
                command = invocation[invocation.index(str(LAUNCHER)) - 1:]
                result = subprocess.run([*command, "--preflight"], cwd=directory,
                                        text=True, capture_output=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(failure, result.stderr + result.stdout)
                self.assertFalse(output.exists())

    def test_manifest_expands_to_fresh_exact_once_paired_cells(self):
        manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
        cells = frozen_cells(manifest)
        self.assertEqual([cell["cell"] for cell in cells], list(range(1, 69)))
        self.assertEqual(len({cell["id"] for cell in cells}), 68)
        self.assertFalse(manifest["automaticRetry"])
        self.assertFalse(manifest["rerunAllowed"])
        self.assertEqual(manifest["spec129Policy"], "hash-only-never-invoke")
        self.assertEqual(len(manifest["statistics"]["seeds"]), 22)
        self.assertIn("failed", manifest["statistics"]["failedTrialPolicy"])
        self.assertEqual(sum("seed" in cell for cell in cells), 44)

    def test_manifest_covers_graph_modes_and_failure_boundaries(self):
        manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))
        cells = frozen_cells(manifest)
        self.assertTrue({"disjoint", "identical", "nested", "partial", "cycle"}
                        <= {cell["graph"] for cell in cells})
        self.assertEqual({"centralized", "lease-only"},
                         {cell["mode"] for cell in cells})
        faults = {cell["fault"] for cell in cells}
        self.assertTrue({"requester-after-reserve", "provider-after-decision",
                         "authority-before-grant", "asymmetric-partition",
                         "equal-expiry", "provider-restart", "split-brain",
                         "capability-mismatch"} <= faults)
        serialized = MANIFEST.read_text(encoding="utf-8").lower()
        self.assertNotIn("run_spec129", serialized)
        self.assertNotIn("uav", serialized)
        self.assertNotIn("codec", serialized)

    def test_runner_manifest_validation_rejects_reuse_and_missing_coverage(self):
        manifest = load_manifest(MANIFEST); validate_manifest(manifest)
        duplicate = json.loads(json.dumps(manifest))
        duplicate["cells"][-1]["id"] = duplicate["cells"][-2]["id"]
        with self.assertRaisesRegex(RuntimeError, "duplicate"):
            validate_manifest(duplicate)
        missing = json.loads(json.dumps(manifest))
        for value in missing["cells"]:
            if value["graph"] == "disjoint":
                value["graph"] = "identical"
        with self.assertRaisesRegex(RuntimeError, "coverage"):
            validate_manifest(missing)
        retry = json.loads(json.dumps(manifest)); retry["automaticRetry"] = True
        with self.assertRaisesRegex(RuntimeError, "retry"):
            validate_manifest(retry)

    def test_analyzer_keeps_expected_unavailability_and_reports_mapping_ratio(self):
        manifest = load_manifest(MANIFEST)
        cell = next(value for value in frozen_cells(manifest)
                    if value["fault"] == "asymmetric-partition")
        metrics = {name: 0 for name in METRIC_SCHEMA}
        metrics.update({"mappingDataCount": 4, "newMappingDataCount": 1,
                        "returnedNewMappingRatio": .25,
                        "unavailableCount": 1})
        raw = {"scenario": cell["id"], "passed": True, "invocationCount": 1,
               "manifestDigest": __import__("hashlib").sha256(
                   MANIFEST.read_bytes()).hexdigest(),
               "metrics": metrics, "checks": {"realMiniNDN": True},
               "providers": [],
               "providerObservations": [provider_snapshot(name) for name in PROVIDERS]}
        digest = __import__("hashlib").sha256(MANIFEST.read_bytes()).hexdigest()
        row = analyze_cell(cell, raw, 0, manifest, manifest_digest=digest)
        self.assertTrue(row["accepted"])
        for invalid in (dict(raw, requesters=[{"harnessError": True}]),
                        dict(raw, metrics=dict(metrics, staleRejectCount=1))):
            self.assertFalse(analyze_cell(cell, invalid, 0, manifest,
                                          manifest_digest=digest)["accepted"])
        missing_evidence = dict(raw, providerObservations=raw["providerObservations"][:2])
        self.assertFalse(analyze_cell(cell, missing_evidence, 0, manifest,
                                      manifest_digest=digest)["accepted"])
        self.assertFalse(analyze_cell(cell, raw, 0, manifest,
                                    manifest_digest="0" * 64)["accepted"])
        self.assertEqual(row["availabilityOutcome"], "unavailable")
        raw["metrics"]["returnedNewMappingRatio"] = .5
        self.assertFalse(analyze_cell(cell, raw, 0, manifest, manifest_digest=digest)["accepted"])
        del raw["metrics"]["payloadDataCount"]
        self.assertFalse(analyze_cell(cell, raw, 0, manifest, manifest_digest=digest)["accepted"])

    def test_reservation_evidence_counts_overlap_and_pre_shutdown_orphan(self):
        records = [
            {"sequence": sequence, "provider_boot_epoch": "boot1",
             "kind": "ACQUIRE", "units": 1, "reservation_id": f"lease-{sequence}",
             "request_identity": [f"/user/{sequence}", f"request-{sequence}", 1]}
            for sequence in (1, 2)
        ]
        reservations = [
            {"reservation_id": event["reservation_id"], "requester": event["request_identity"][0],
             "request_id": event["request_identity"][1], "attempt": 1,
             "state": "TENTATIVE", "tentative_expires_at_ms": deadline}
            for event, deadline in zip(records, (9, 11))
        ]
        observed = [provider_snapshot(PROVIDERS[0], events=records, reservations=reservations),
                    *[provider_snapshot(name) for name in PROVIDERS[1:]]]
        terminal_events = records + [
            dict(event, kind="RELEASE", sequence=index)
            for index, event in enumerate(records, 3)
        ]
        terminal = [provider_snapshot(PROVIDERS[0], events=terminal_events)]
        self.assertEqual(reservation_safety(terminal, observed, PROVIDERS), (1, 1))

        missing_reservation = dict(observed[0], reservations=reservations[:1])
        with self.assertRaisesRegex(ValueError, "missing from the Provider snapshot"):
            reservation_safety(terminal, [missing_reservation, *observed[1:]], PROVIDERS)
        stopped = dict(observed[0], reason="STOPPED")
        with self.assertRaisesRegex(ValueError, "after shutdown"):
            reservation_safety(terminal, [stopped, *observed[1:]], PROVIDERS)
        stale = dict(observed[0], leaseHorizonMs=11)
        with self.assertRaisesRegex(ValueError, "does not cover the declared lease horizon"):
            reservation_safety(terminal, [stale, *observed[1:]], PROVIDERS)
        conflicting = dict(terminal[0], ledgerEvents=[dict(records[0], units=2), *terminal_events[1:]])
        with self.assertRaisesRegex(ValueError, "inconsistent snapshots"):
            reservation_safety([conflicting], observed, PROVIDERS)

    def test_synthetic_parser_fixture_cannot_launch_a_campaign(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "must-not-exist"
            result = subprocess.run([sys.executable, str(ROOT / "Experiments/run_spec130_concurrent_fault_matrix.py"),
                "--manifest", str(MANIFEST), "--prior-spec-root", tmp,
                "--prior-evidence-root", tmp, "--output-root", str(output), "--dry-run"],
                capture_output=True, text=True, timeout=10)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("SYNTHETIC_MANIFEST_NOT_EXECUTABLE", result.stderr)
            self.assertFalse(output.exists())

    def test_explicit_prior_inputs_outside_checkout_remain_hash_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            definition, evidence = root / "definition", root / "evidence"
            definition.mkdir(); evidence.mkdir()
            (definition / "input.json").write_text("synthetic definition")
            retained = evidence / "result.json"
            retained.write_text("synthetic evidence A")
            before = hash_spec129_evidence(definition, evidence)
            self.assertEqual(set(before), {"prior-definition/input.json", "prior-evidence/result.json"})
            retained.write_text("synthetic evidence B")
            after = hash_spec129_evidence(definition, evidence)
            self.assertNotEqual(before, after)
            self.assertEqual(after["prior-definition/input.json"], before["prior-definition/input.json"])

    def test_root_and_single_writer_process_guards(self):
        with self.assertRaises(PermissionError):
            validate_live_invoker(1000)
        validate_live_invoker(0)
        process = "200 1 S 3 root python3 NDNSF_DI_ConcurrentFaultBoundaries_Minindn.py"
        self.assertEqual(owner_processes(process), [process])
        old = "201 1 S 3 root python3 run_spec129_selection_gated_deployment_matrix.py"
        self.assertEqual(owner_processes(old), [old])


if __name__ == "__main__":
    unittest.main()
