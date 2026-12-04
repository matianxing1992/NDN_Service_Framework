"""Verify the offline Qwen4 material directory and source rejection boundaries."""

import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

try:
    import onnx
except ImportError:
    onnx = None


TOOL = Path(__file__).resolve().parents[2] / "Experiments/prepare-qwen4-onnx-weights.py"
INDEX_FILE = "model.safetensors.index.json"
PLE_PREFIX = "model.language_model.layers.1.ple.ple_embedding.ngram_embedding"


def fixture(root, *, missing_ple=False, wrong_geometry=False, wrong_index=False):
    payloads_by_shard = [{}, {}]
    for index in sorted(range(127 if missing_ple else 128), key=str):
        shape = [257] if wrong_geometry and index == 120 else [1, 257]
        payloads_by_shard[index % 2][f"{PLE_PREFIX}.shard_{index}.weight"] = (
            "BF16", shape, struct.pack("<H", 0x3F00 + index) * 257)
    head = struct.pack("<2H", 0x3F80, 0x4000)
    payloads_by_shard[0]["lm_head.weight"] = ("BF16", [1, 2], head)
    payloads_by_shard[1]["model.language_model.test_indices"] = ("I64", [1], struct.pack("<q", 27))
    payloads_by_shard[1]["model.visual.fixture"] = ("BF16", [1], b"\x11\x22")
    index, total_bytes = {}, 0
    shards = [f"model-{i:05}-of-00002.safetensors" for i in (1, 2)]
    for filename, members in zip(shards, payloads_by_shard):
        header = {}
        data = bytearray()
        for name, (dtype, shape, payload) in members.items():
            header[name] = dict(dtype=dtype, shape=shape, data_offsets=[len(data), len(data) + len(payload)])
            data.extend(payload)
            index[name] = filename
        raw = json.dumps(header).encode()
        raw += b" " * (-len(raw) % 8)
        (root / filename).write_bytes(struct.pack("<Q", len(raw)) + raw + data)
        total_bytes += len(data)
    if wrong_index:
        index["lm_head.weight"] = shards[1]
    (root / INDEX_FILE).write_text(json.dumps(dict(weight_map=index, metadata=dict(total_size=total_bytes))))
    lock = {"revision": "b" * 40, "files": {}}
    for path in root.iterdir():
        raw = path.read_bytes()
        lock["files"][path.name] = dict(path=path.name, bytes=len(raw), sha256=hashlib.sha256(raw).hexdigest())
    (root / "lock.json").write_text(json.dumps(lock))
    return shards, head


@unittest.skipIf(onnx is None, "offline ONNX preparation tools are not installed")
class Qwen4OnnxWeightsTest(unittest.TestCase):
    def pack(self, root, destination):
        return subprocess.run([sys.executable, str(TOOL), "--source", str(root),
                               "--lock", str(root / "lock.json"), "--output", str(destination)],
                              capture_output=True, text=True)

    def test_external_initializers_preserve_bytes_and_numeric_ple_order(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory)
            _, head = fixture(source)
            destination = source / "result"
            result = self.pack(source, destination)
            self.assertEqual(result.returncode, 0, result.stderr)
            receipt = json.loads(result.stdout)
            for asset in receipt["files"].values():
                contents = (destination / asset["path"]).read_bytes()
                self.assertEqual(len(contents), asset["bytes"])
                self.assertEqual(hashlib.sha256(contents).hexdigest(), asset["sha256"])
            initializer = onnx.GraphProto.FromString((destination / "initializers.pb").read_bytes())
            self.assertEqual(receipt["initializers"], 3)
            self.assertEqual(
                [tensor.name for tensor in initializer.initializer],
                ["lm_head.weight", "model.language_model.test_indices", PLE_PREFIX + ".weight"])
            for tensor in initializer.initializer:
                self.assertEqual(tensor.data_location, onnx.TensorProto.EXTERNAL)
                self.assertFalse(tensor.raw_data)
                onnx.external_data_helper.load_external_data_for_tensor(tensor, str(destination))
            self.assertEqual(initializer.initializer[0].raw_data, head)
            self.assertEqual(struct.unpack("<q", initializer.initializer[1].raw_data), (27,))
            ple = initializer.initializer[2]
            self.assertEqual(list(ple.dims), [128, 257])
            self.assertEqual(ple.data_type, onnx.TensorProto.BFLOAT16)
            self.assertEqual(ple.raw_data, b"".join(struct.pack("<H", 0x3F00 + k) * 257
                                                   for k in range(128)))
            before = (destination / "initializers.pb").read_bytes()
            self.assertNotEqual(self.pack(source, destination).returncode, 0)
            self.assertEqual((destination / "initializers.pb").read_bytes(), before)

    def test_bad_sources_fail_before_publishing_material(self):
        cases = {
            "bad_hash": ({}, "ASSET_FILE_COMMITMENT_MISMATCH"),
            "truncated": ({}, "QWEN4_SOURCE_SIZE"),
            "missing_ple": ({"missing_ple": True}, "QWEN4_PLE_SHARD_SET"),
            "wrong_geometry": ({"wrong_geometry": True}, "QWEN4_PLE_SHARD_GEOMETRY"),
            "wrong_index": ({"wrong_index": True}, "QWEN4_SHARD_INDEX_MISMATCH"),
        }
        for case, (options, boundary) in cases.items():
            with self.subTest(case=case), tempfile.TemporaryDirectory() as directory:
                source = Path(directory)
                shards, _ = fixture(source, **options)
                path = source / shards[0]
                original = path.read_bytes()
                if case == "bad_hash":
                    path.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
                if case == "truncated":
                    path.write_bytes(original[:-1])
                destination = source / "result"
                result = self.pack(source, destination)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(boundary, result.stderr)
                self.assertFalse(destination.exists())


if __name__ == "__main__":
    unittest.main()
