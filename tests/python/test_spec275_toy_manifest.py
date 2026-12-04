"""Keep the Qwen4 toy manifest aligned with its documented structure."""
import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MANIFEST = ROOT / "tests/fixtures/spec275/qwen4-toy-manifest.json"


class Qwen4ToyManifestTest(unittest.TestCase):
    def setUp(self):
        self.manifest = json.loads(MANIFEST.read_text(encoding="utf-8"))

    def test_layer_types_match_reference_pattern(self):
        layer_types = self.manifest["layer_types"]
        expected = [index for index in range(40) if (index + 1) % 4 == 0]
        self.assertEqual(layer_types["full_attention_indices"], expected)
        self.assertEqual(layer_types["linear_attention_count"], 30)

    def test_ple_and_dimensions(self):
        self.assertEqual(self.manifest["layers"], 40)
        self.assertEqual(self.manifest["hidden_size"], 64)
        self.assertEqual(self.manifest["hc_count"], 4)
        self.assertEqual(self.manifest["ple_layer_indices"], [1])
        self.assertEqual(self.manifest["ple"]["table_rows"], 1024)
        self.assertEqual(self.manifest["indexer"]["head_dim"], 8)
        self.assertEqual(self.manifest["indexer"]["budget"], 16)
        self.assertNotIn("tp_split", self.manifest)

    def test_moe_and_layout(self):
        moe = self.manifest["moe"]
        self.assertEqual((moe["experts"], moe["top_k"]), (256, 8))
        self.assertEqual(self.manifest["cut"], 20)
        self.assertEqual(self.manifest["ep_split"], [128, 128])

    def test_custom_op_identity(self):
        self.assertEqual(self.manifest["custom_op_domain"], "ndnsf.qwen4")
        self.assertEqual(self.manifest["custom_op_library"],
                         "libndnsf-qwen4-custom-ops.so")


if __name__ == "__main__":
    unittest.main()
