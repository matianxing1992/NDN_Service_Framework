"""The GGUF preparation entry must seal only tool-validated local inputs."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import struct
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
import hashlib, json, os, sys
arguments = sys.argv[1:]
if arguments and arguments[0] == "--verify":
    print("{}")
    sys.exit(0)
shards = arguments
if os.environ.get("FAKE_FAIL") == "1":
    print("GGUF_TOOL_FAILURE", file=sys.stderr)
    sys.exit(1)
if arguments and arguments[0] == "--roles-from-index":
    with open(arguments[1], "rb") as source:
        material = source.read()
    digest = "sha256:" + hashlib.sha256(material.rstrip(b"\n")).hexdigest()
    if len(arguments) == 3 and arguments[2] != digest:
        print("GGUF_INDEX_DIGEST_MISMATCH", file=sys.stderr)
        sys.exit(1)
    print(json.dumps({"schema": "ndnsf-di-gguf-role-materials-v1",
                      "blockCount": 40, "shardCount": len(json.loads(material)["shards"]),
                      "materialIndexDigest": digest,
                      "roles": [{"role": "fixed.embedding"}]}))
else:
    suffix = os.environ.get("FAKE_PATH_SUFFIX", "")
    print(json.dumps({"schema": "ndnsf-di-gguf-material-index-v2",
                      "shards": [{"path": shard + suffix,
                                  "bytes": os.path.getsize(shard),
                                  "sha256": "sha256:" + "0" * 64} for shard in shards]}))
'''


def add_string(buffer, value):
    buffer += struct.pack("<Q", len(value)) + value.encode()


def add_u32(buffer, value):
    buffer += struct.pack("<I", value)


def add_u64(buffer, value):
    buffer += struct.pack("<Q", value)


def synthetic_full_shard(path, drop_routed_layer=None):
    """One 40-layer shard with the required role closure and tiny tensors."""
    tensors = []
    offset = 0
    def add(name, type_id, dims, byte_count):
        nonlocal offset
        tensors.append((name, type_id, dims, offset))
        offset = (offset + byte_count + 31) // 32 * 32
    add("token_embd.weight", 16, [256], 66)
    add("output.weight", 16, [256], 66)
    add("output_norm.weight", 0, [256], 1024)
    add("per_layer_token_embd.weight", 20, [32], 18)
    for layer in range(40):
        add(f"blk.{layer}.attn_q.weight", 16, [256], 66)
        if layer != drop_routed_layer:
            add(f"blk.{layer}.ffn_gate_exps.weight", 16, [256], 66)
        add(f"blk.{layer}.ffn_gate_shexp.weight", 16, [256], 66)
        if layer in (1, 14):
            add(f"blk.{layer}.engram_gate.weight", 16, [256], 66)
    buffer = bytearray(b"GGUF")
    add_u32(buffer, 3)
    add_u64(buffer, len(tensors))
    add_u64(buffer, 3)
    add_string(buffer, "general.alignment")
    add_u32(buffer, 4)
    add_u32(buffer, 32)
    add_string(buffer, "split.no")
    add_u32(buffer, 4)
    add_u32(buffer, 0)
    add_string(buffer, "deepseek41.block_count")
    add_u32(buffer, 4)
    add_u32(buffer, 40)
    for name, type_id, dims, tensor_offset in tensors:
        add_string(buffer, name)
        add_u32(buffer, len(dims))
        for dim in dims:
            add_u64(buffer, dim)
        add_u32(buffer, type_id)
        add_u64(buffer, tensor_offset)
    while len(buffer) % 32:
        buffer.append(0)
    data = offset
    buffer.extend(b"\0" * data)
    Path(path).write_bytes(buffer)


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
        self.assertEqual(material["schema"], "ndnsf-di-gguf-material-index-v2")
        roles = json.loads((output / "role-materials.json").read_text())
        self.assertEqual(roles["shardCount"], 2)
        self.assertTrue((output / "preparation.json").is_file())

    def test_five_shard_1214_layout_is_sealed(self):
        shards = []
        for index in range(5):
            shard = self.root / (
                f"DeepSeek-V4.1-Flash-1214-UD-IQ1_M-{index + 1:05d}-of-00005.gguf")
            shard.write_bytes(b"GGUF" + bytes([index]))
            shards.append(shard)
        output = self.root / "material-five"
        receipt = prepare.prepare(output, shards, self.tool)
        self.assertEqual(len(receipt["shards"]), 5)
        material = json.loads((output / "material-index.json").read_text())
        self.assertEqual(len(material["shards"]), 5)
        roles = json.loads((output / "role-materials.json").read_text())
        self.assertEqual(roles["shardCount"], 5)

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

    @unittest.skipUnless(os.environ.get("NDNSF_GGUF_TOOL"),
                         "set NDNSF_GGUF_TOOL to an ndnsf-di-gguf-index binary")
    def test_real_native_tool_rejects_truncated_and_wrong_role_shards(self):
        tool = os.environ["NDNSF_GGUF_TOOL"]
        truncated = self.root / "truncated.gguf"
        synthetic_full_shard(truncated)
        truncated.write_bytes(truncated.read_bytes()[:64])
        with self.assertRaisesRegex(ValueError, "GGUF_NATIVE_TOOL_FAILED"):
            prepare.prepare(self.root / "truncated-out", [truncated], tool)
        self.assertFalse((self.root / "truncated-out").exists())

        wrong_role = self.root / "wrong-role.gguf"
        synthetic_full_shard(wrong_role, drop_routed_layer=7)
        with self.assertRaisesRegex(ValueError, "GGUF_NATIVE_TOOL_FAILED"):
            prepare.prepare(self.root / "wrong-role-out", [wrong_role], tool)
        self.assertFalse((self.root / "wrong-role-out").exists())

        corrupt = self.root / "corrupt.gguf"
        corrupt.write_bytes(b"XXXX" + b"\0" * 128)
        with self.assertRaisesRegex(ValueError, "GGUF_NATIVE_TOOL_FAILED"):
            prepare.prepare(self.root / "corrupt-out", [corrupt], tool)
        self.assertFalse((self.root / "corrupt-out").exists())

    @unittest.skipUnless(os.environ.get("NDNSF_GGUF_TOOL"),
                         "set NDNSF_GGUF_TOOL to an ndnsf-di-gguf-index binary")
    def test_real_native_tool_accepts_synthetic_role_closure(self):
        shard = self.root / "synthetic-full.gguf"
        synthetic_full_shard(shard)
        output = self.root / "material-native"
        tool = os.environ["NDNSF_GGUF_TOOL"]
        expected = {shard.name: {"bytes": shard.stat().st_size,
                                 "sha256": hashlib.sha256(shard.read_bytes()).hexdigest()}}
        receipt = prepare.prepare(output, [shard], tool, expected)
        self.assertEqual(receipt["roleMaterials"]["blockCount"], 40)
        self.assertEqual(receipt["roleMaterials"]["roles"], 126)
        self.assertEqual(receipt["expectedDigestVerification"], "verified")
        material_path = output / "material-index.json"
        roles_path = output / "role-materials.json"
        digest = "sha256:" + hashlib.sha256(material_path.read_bytes().rstrip(b"\n")).hexdigest()
        self.assertEqual(receipt["roleMaterials"]["materialIndexDigest"], digest)
        reopened = subprocess.check_output([tool, "--roles-from-index", material_path])
        self.assertEqual(reopened, roles_path.read_bytes())
        # A pinned catalog can be derived before the source shard is mounted.
        unmounted = shard.rename(self.root / "temporarily-unmounted.gguf")
        try:
            pinned = subprocess.check_output([tool, "--roles-from-index", material_path, digest])
        finally:
            unmounted.rename(shard)
        self.assertEqual(pinned, reopened)
        wrong = "sha256:" + "0" * 64
        rejected = subprocess.run([tool, "--roles-from-index", material_path, wrong],
                                  capture_output=True)
        self.assertEqual(rejected.returncode, 1)
        self.assertEqual(rejected.stdout, b"")
        self.assertIn(b"GGUF_INDEX_DIGEST_MISMATCH", rejected.stderr)
        verify = [tool, "--verify", str(material_path), str(roles_path)]
        reopened = subprocess.run(verify, capture_output=True, text=True, check=True)
        self.assertEqual(json.loads(reopened.stdout), {"ok": True})

        role_bytes = roles_path.read_bytes()
        changed_roles = json.loads(role_bytes)
        changed_roles["roles"][0]["tensors"][0]["offset"] += 1
        roles_path.write_text(json.dumps(changed_roles))
        rejected = subprocess.run(verify, capture_output=True, text=True, check=False)
        self.assertEqual(rejected.returncode, 1)
        self.assertIn("GGUF_ROLE_INDEX_MISMATCH", rejected.stderr)

        changed_roles = json.loads(role_bytes)
        changed_roles["roles"][0]["tensors"][0]["offset"] = float(
            changed_roles["roles"][0]["tensors"][0]["offset"])
        roles_path.write_text(json.dumps(changed_roles))
        rejected = subprocess.run(verify, capture_output=True, text=True, check=False)
        self.assertEqual(rejected.returncode, 1)
        self.assertIn("GGUF_ROLE_INDEX_MISMATCH", rejected.stderr)

        roles_path.write_bytes(role_bytes)
        shard_bytes = shard.read_bytes()
        shard.write_bytes(shard_bytes[:-1] + b"\x01")
        rejected = subprocess.run(verify, capture_output=True, text=True, check=False)
        self.assertEqual(rejected.returncode, 1)
        self.assertIn("GGUF_INDEX_MISMATCH", rejected.stderr)

    @unittest.skipUnless(os.environ.get("NDNSF_GGUF_TOOL"),
                         "set NDNSF_GGUF_TOOL to an ndnsf-di-gguf-index binary")
    def test_pinned_launch_preflight_reads_node_local_shards(self):
        shard = self.root / "model.gguf"
        synthetic_full_shard(shard)
        metadata_shard = self.root / "metadata.gguf"
        metadata_shard.write_bytes(struct.pack("<4sIQQ", b"GGUF", 3, 0, 0) + b"\0" * 8)
        output = self.root / "material-local"
        tool = os.environ["NDNSF_GGUF_TOOL"]
        prepare.prepare(output, sorted([metadata_shard, shard]), tool)
        material = output / "material-index.json"
        roles = output / "role-materials.json"
        pinned = "sha256:" + hashlib.sha256(material.read_bytes().rstrip(b"\n")).hexdigest()

        node_directory = self.root / "node-cache"
        node_directory.mkdir()
        check = [tool, "--verify-pinned", str(material), str(roles), pinned, str(node_directory)]
        missing = subprocess.run(check, capture_output=True, text=True, check=False)
        self.assertEqual(missing.returncode, 1)
        self.assertIn("GGUF_OPEN_FAILED", missing.stderr)

        shard.rename(node_directory / shard.name)
        check_role = check + ["fixed.embedding"]
        reopened = subprocess.run(check_role, capture_output=True, text=True, check=True)
        self.assertEqual(json.loads(reopened.stdout), {"ok": True, "shards": 1})
        missing = subprocess.run(check, capture_output=True, text=True, check=False)
        self.assertEqual(missing.returncode, 1)
        self.assertIn("GGUF_OPEN_FAILED", missing.stderr)
        metadata_shard.rename(node_directory / metadata_shard.name)
        reopened = subprocess.run(check, capture_output=True, text=True, check=True)
        self.assertEqual(json.loads(reopened.stdout), {"ok": True, "shards": 2})
        wrong_digest = check[:-2] + ["sha256:" + "0" * 64, check[-1]]
        rejected = subprocess.run(wrong_digest, capture_output=True, text=True, check=False)
        self.assertEqual(rejected.returncode, 1)
        self.assertIn("GGUF_INDEX_DIGEST_MISMATCH", rejected.stderr)

        changed_roles = json.loads(roles.read_text())
        changed_roles["roles"].pop()
        roles.write_text(json.dumps(changed_roles))
        rejected = subprocess.run(check_role, capture_output=True, text=True, check=False)
        self.assertEqual(rejected.returncode, 1)
        self.assertIn("GGUF_ROLE_INDEX_MISMATCH", rejected.stderr)

    def test_expected_digest_mismatch_is_rejected(self):
        expected = {self.shards[0].name: {"bytes": self.shards[0].stat().st_size,
                                          "sha256": "f" * 64}}
        with self.assertRaisesRegex(ValueError, "GGUF_SHARD_DIGEST_MISMATCH"):
            prepare.prepare(self.root / "digest", self.shards, self.tool, expected)

    def test_expected_manifest_must_cover_every_shard(self):
        expected = {self.shards[0].name: {"bytes": self.shards[0].stat().st_size,
                                          "sha256": "0" * 64}}
        with self.assertRaisesRegex(ValueError, "GGUF_EXPECTED_SHARD_MISSING"):
            prepare.prepare(self.root / "partial-digest", self.shards, self.tool, expected)

    def test_native_entry_must_match_each_shard_path(self):
        expected = {shard.name: {"bytes": shard.stat().st_size, "sha256": "0" * 64}
                    for shard in self.shards}
        previous = os.environ.get("FAKE_PATH_SUFFIX")
        os.environ["FAKE_PATH_SUFFIX"] = ".other"
        try:
            with self.assertRaisesRegex(ValueError, "GGUF_MATERIAL_SHARD_ENTRY_MISSING"):
                prepare.prepare(self.root / "path-mismatch", self.shards, self.tool, expected)
        finally:
            if previous is None:
                os.environ.pop("FAKE_PATH_SUFFIX", None)
            else:
                os.environ["FAKE_PATH_SUFFIX"] = previous

    def test_basename_collision_is_rejected(self):
        other = self.root / "other"
        other.mkdir()
        duplicate = other / self.shards[0].name
        duplicate.write_bytes(b"x")
        with self.assertRaisesRegex(ValueError, "GGUF_SHARD_BASENAME_COLLISION"):
            prepare.resolve_shards([str(self.shards[0]), str(duplicate)])

    def test_plan_does_not_write(self):
        output = self.root / "material"
        printed = io.StringIO()
        with contextlib.redirect_stdout(printed):
            self.assertEqual(prepare.main(["--native-tool", str(self.tool),
                                           "--output", str(output),
                                           "--shard", str(self.shards[0]),
                                           "--plan"]), 0)
        self.assertNotIn("blockCount", printed.getvalue())
        self.assertFalse(output.exists())

    def test_source_manifest_format_is_accepted(self):
        manifest = self.root / "source-manifest.json"
        manifest.write_text(json.dumps({
            "schema": "ndnsf-model-source-manifest-v1",
            "files": [{"path": "source/model.gguf", "bytes": 4,
                       "sha256": "a" * 64}]}))
        rows = prepare.expected_shard_rows(manifest)
        self.assertEqual(rows["model.gguf"]["bytes"], 4)
        self.assertEqual(rows["model.gguf"]["sha256"], "a" * 64)

    def test_expected_manifest_basename_collision_is_rejected(self):
        manifest = self.root / "expected.json"
        manifest.write_text(json.dumps({
            "a/model.gguf": {"bytes": 1, "sha256": "0" * 64},
            "b/model.gguf": {"bytes": 1, "sha256": "1" * 64}}))
        with self.assertRaisesRegex(ValueError, "GGUF_EXPECTED_SHARD_AMBIGUOUS"):
            prepare.expected_shard_rows(manifest)


if __name__ == "__main__":
    unittest.main()
