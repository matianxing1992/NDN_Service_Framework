"""DI_NativeRequester rejects cross-round output aliasing before any runtime work.

The two independent requests reuse one PreparedModel but each round writes its
result with truncation before the following round reloads its own input and
options.  The native preflight therefore compares every declared output with
every round's read-only files by file identity, so a hard link, a symbolic
link, or another spelling of the same file cannot smuggle an output onto a turn
input or options file.  Every rejection must happen before Runtime::open and
before any request is submitted.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BINARY = Path(os.environ.get("NDNSF_NATIVE_REQUESTER_BINARY") or
              ROOT / "build/examples/DI_NativeRequester")

INPUT_FIRST = "first-input.bin"
INPUT_SECOND = "second-input.bin"
OPTIONS_FIRST = "first-options.json"
OPTIONS_SECOND = "second-options.json"
OUTPUT_FIRST = "evidence/first-output.json"
OUTPUT_SECOND = "evidence/second-output.json"
STATISTICS = "statistics/requester.jsonl"
REQUEST_MARKERS = ("NATIVE_INDEPENDENT_REQUEST_BEGIN", "NATIVE_CONVERSATION_TURN_START",
                   "NATIVE_REQUEST_SUCCEEDED")


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def turns(first_output=OUTPUT_FIRST):
    return [
        {"input_file": INPUT_FIRST, "options_file": OPTIONS_FIRST,
         "output_file": first_output},
        {"input_file": INPUT_SECOND, "options_file": OPTIONS_SECOND,
         "output_file": OUTPUT_SECOND},
    ]


@unittest.skipUnless(BINARY.is_file(), "requires the DI_NativeRequester build product")
class NativeRequesterConfigValidationTest(unittest.TestCase):
    def setUp(self):
        self._temporary = tempfile.TemporaryDirectory()
        self.root = Path(self._temporary.name)
        (self.root / "evidence").mkdir()
        (self.root / "statistics").mkdir()
        (self.root / INPUT_FIRST).write_bytes(b"first round input\n")
        (self.root / INPUT_SECOND).write_bytes(b"second round input\n")
        (self.root / OPTIONS_FIRST).write_text(
            json.dumps({"generationId": "first-round"}), encoding="utf-8")
        (self.root / OPTIONS_SECOND).write_text(
            json.dumps({"generationId": "second-round"}), encoding="utf-8")

    def tearDown(self):
        self._temporary.cleanup()

    def write_config(self, declared_turns, **extra):
        config = {
            "schema": "ndnsf-di-native-requester-v1",
            "core": {"requester_identity": "/user"},
            "model_input": {
                "mode": "source",
                "repo_target": {"repo_node": "/repo",
                                "provider_identity": "/repo/provider",
                                "service_prefix": "/repo/service"},
                "preparation_state_file": "state.json",
                "private_handle_file": "handle.bin",
            },
            "request": {"independent_requests": True},
            "statistics_file": STATISTICS,
            "turns": declared_turns,
        }
        config.update(extra)
        path = self.root / "requester.json"
        path.write_text(json.dumps(config), encoding="utf-8")
        return path

    def run_requester(self):
        completed = subprocess.run(
            [str(BINARY), "--config", str(self.root / "requester.json")],
            cwd=self.root, capture_output=True, text=True, timeout=120)
        self.combinedOutput = completed.stdout + completed.stderr
        return completed

    def read_only_digests(self):
        return {name: sha256(self.root / name)
                for name in (INPUT_FIRST, INPUT_SECOND, OPTIONS_FIRST, OPTIONS_SECOND)}

    def assert_preflight_rejection(self, completed, message):
        self.assertEqual(completed.returncode, 1, self.combinedOutput)
        self.assertIn("NATIVE_REQUESTER_FAILED: " + message, completed.stderr)
        self.assertNotIn("NATIVE_REQUEST_STAGE_FAILED", completed.stderr)
        for marker in REQUEST_MARKERS:
            self.assertNotIn(marker, self.combinedOutput)
        self.assertFalse((self.root / STATISTICS).exists(),
                         "rejection must happen before the statistics file is opened")

    def test_first_round_output_hard_linked_to_second_round_input_is_rejected(self):
        os.link(self.root / INPUT_SECOND, self.root / OUTPUT_FIRST)
        before = self.read_only_digests()
        self.write_config(turns())
        completed = self.run_requester()
        self.assert_preflight_rejection(
            completed,
            "independent request output turn 0 output_file " +
            str(self.root / OUTPUT_FIRST) +
            " conflicts with turn 1 input_file " + str(self.root / INPUT_SECOND))
        self.assertEqual(before, self.read_only_digests())
        self.assertEqual((self.root / OUTPUT_FIRST).read_bytes(), b"second round input\n")
        self.assertFalse((self.root / OUTPUT_SECOND).exists())

    def test_first_round_output_hard_linked_to_second_round_options_is_rejected(self):
        os.link(self.root / OPTIONS_SECOND, self.root / OUTPUT_FIRST)
        before = self.read_only_digests()
        self.write_config(turns())
        completed = self.run_requester()
        self.assert_preflight_rejection(
            completed,
            "independent request output turn 0 output_file " +
            str(self.root / OUTPUT_FIRST) +
            " conflicts with turn 1 options_file " + str(self.root / OPTIONS_SECOND))
        self.assertEqual(before, self.read_only_digests())
        self.assertEqual((self.root / OUTPUT_FIRST).read_bytes(),
                         (self.root / OPTIONS_SECOND).read_bytes())
        self.assertFalse((self.root / OUTPUT_SECOND).exists())

    def test_first_round_output_sharing_second_round_input_path_is_rejected(self):
        before = self.read_only_digests()
        self.write_config(turns(first_output=INPUT_SECOND))
        completed = self.run_requester()
        self.assert_preflight_rejection(
            completed,
            "independent request output turn 0 output_file " +
            str(self.root / INPUT_SECOND) +
            " conflicts with turn 1 input_file " + str(self.root / INPUT_SECOND))
        self.assertEqual(before, self.read_only_digests())

    def test_round_output_sharing_its_own_input_path_is_rejected(self):
        before = self.read_only_digests()
        self.write_config(turns(first_output=INPUT_FIRST))
        completed = self.run_requester()
        self.assert_preflight_rejection(
            completed,
            "independent request output turn 0 output_file " +
            str(self.root / INPUT_FIRST) +
            " conflicts with turn 0 input_file " + str(self.root / INPUT_FIRST))
        self.assertEqual(before, self.read_only_digests())

    def test_absolute_spelling_of_a_relative_turn_file_is_rejected(self):
        before = self.read_only_digests()
        self.write_config(turns(first_output=str(self.root / INPUT_SECOND)))
        completed = self.run_requester()
        self.assert_preflight_rejection(
            completed,
            "independent request output turn 0 output_file " +
            str(self.root / INPUT_SECOND) +
            " conflicts with turn 1 input_file " + str(self.root / INPUT_SECOND))
        self.assertEqual(before, self.read_only_digests())

    def test_output_symlink_to_second_round_input_is_rejected(self):
        (self.root / OUTPUT_FIRST).symlink_to(self.root / INPUT_SECOND)
        before = self.read_only_digests()
        self.write_config(turns())
        completed = self.run_requester()
        self.assert_preflight_rejection(
            completed,
            "independent request output turn 0 output_file " +
            str(self.root / OUTPUT_FIRST) +
            " conflicts with turn 1 input_file " + str(self.root / INPUT_SECOND))
        self.assertEqual(before, self.read_only_digests())
        self.assertFalse((self.root / OUTPUT_SECOND).exists())

    def test_legal_independent_paths_pass_the_preflight(self):
        # The documented combination check runs only after readTurnSpecs has
        # accepted the whole layout; reaching it proves the output preflight
        # did not reject four distinct, independent files.
        before = self.read_only_digests()
        self.write_config(turns(), conversation={})
        completed = self.run_requester()
        self.assertEqual(completed.returncode, 1, self.combinedOutput)
        self.assertIn("NATIVE_REQUESTER_FAILED: request.independent_requests cannot be "
                      "combined with conversation", completed.stderr)
        self.assertNotIn("conflicts with", completed.stderr)
        self.assertNotIn("independent request output", completed.stderr)
        for marker in REQUEST_MARKERS:
            self.assertNotIn(marker, self.combinedOutput)
        self.assertFalse((self.root / STATISTICS).exists())
        self.assertEqual(before, self.read_only_digests())
        self.assertEqual(sorted(path.name for path in (self.root / "evidence").iterdir()), [])


if __name__ == "__main__":
    unittest.main()
