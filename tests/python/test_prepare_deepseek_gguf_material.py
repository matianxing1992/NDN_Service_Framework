"""The GGUF preparation entry must seal only tool-validated local inputs."""
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "prepare_deepseek_gguf_material",
    ROOT / "Experiments/prepare-deepseek-gguf-material.py")
prepare = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(prepare)


FAKE_TOOL = r'''#!/usr/bin/env python3
import json, os, sys
arguments = sys.argv[1:]
if arguments and arguments[0] == "--verify":
    print("{}")
    sys.exit(0)
shards = arguments[1:] if arguments and arguments[0] == "--roles" else arguments
if os.environ.get("FAKE_FAIL") == "1":
    print("GGUF_TOOL_FAILURE", file=sys.stderr)
    sys.exit(1)
if arguments and arguments[0] == "--roles":
    print(json.dumps({"schema": "ndnsf-di-gguf-role-materials-v1",
                      "blockCount": 40, "shardCount": len(shards),
                      "roles": [{"role": "fixed.embedding"}]}))
else:
    print(json.dumps({"schema": "ndnsf-di-gguf-material-index-v1",
                      "shards": [{"path": shard,
                                  "bytes": os.path.getsize(shard),
                                  "sha256": "0" * 64} for shard in shards]}))
'''


class GgufMaterialPreparationTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        self.tool = self.root / "fake-gguf-index"
        self.tool.write_text(FAKE_TOOL)
        self.tool.chmod(0o700)
        self.shards = []
        for index in range(2):
            shard = self.root / f"model-{index + 1}.gguf"
            shard.write_bytes(b"GGUF" + bytes([index]))
            self.shards.append(shard)

    def tearDown(self):
        self.temporary.cleanup()

    def test_sealed_indexes_are_written_and_reopened(self):
        output = self.root / "material"
        receipt = prepare.prepare(output, self.shards, self.tool)
        self.assertEqual(receipt["schema"], prepare.SCHEMA)
        self.assertEqual(len(receipt["shards"]), 2)
        self.assertEqual(receipt["roleMaterials"]["blockCount"], 40)
        material = json.loads((output / "material-index.json").read_text())
        self.assertEqual(material["schema"], "ndnsf-di-gguf-material-index-v1")
        roles = json.loads((output / "role-materials.json").read_text())
        self.assertEqual(roles["shardCount"], 2)
        self.assertTrue((output / "preparation.json").is_file())

    def test_tool_failure_leaves_no_output(self):
        output = self.root / "material"
        environment = os.environ.copy()
        environment["FAKE_FAIL"] = "1"
        original = prepare.run_tool
        prepare.run_tool = lambda tool, arguments, timeout=600: (
            (_ for _ in ()).throw(ValueError("GGUF_NATIVE_TOOL_FAILED: fixture")))
        try:
            with self.assertRaisesRegex(ValueError, "GGUF_NATIVE_TOOL_FAILED"):
                prepare.prepare(output, self.shards, self.tool)
        finally:
            prepare.run_tool = original
        self.assertFalse(output.exists())

    def test_duplicate_and_symlink_shards_are_rejected(self):
        with self.assertRaisesRegex(ValueError, "GGUF_SHARD_DUPLICATE"):
            prepare.resolve_shards([str(self.shards[0]), str(self.shards[0])])
        link = self.root / "link.gguf"
        link.symlink_to(self.shards[0])
        with self.assertRaisesRegex(ValueError, "GGUF_SHARD_NOT_A_FILE"):
            prepare.resolve_shards([str(link)])

    def test_existing_output_and_size_mismatch_are_rejected(self):
        output = self.root / "material"
        output.mkdir()
        with self.assertRaisesRegex(ValueError, "GGUF_OUTPUT_EXISTS"):
            prepare.prepare(output, self.shards, self.tool)
        expected = {self.shards[0].name: {"bytes": 999999, "sha256": "0" * 64}}
        with self.assertRaisesRegex(ValueError, "GGUF_SHARD_SIZE_MISMATCH"):
            prepare.prepare(self.root / "other", self.shards, self.tool, expected)

    def test_plan_does_not_write(self):
        output = self.root / "material"
        self.assertEqual(prepare.main(["--native-tool", str(self.tool),
                                       "--output", str(output),
                                       "--shard", str(self.shards[0]),
                                       "--plan"]), 0)
        self.assertFalse(output.exists())


if __name__ == "__main__":
    unittest.main()
