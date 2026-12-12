from __future__ import annotations

import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import MagicMock, patch


ROOT = Path(__file__).resolve().parents[2]


class DocumentedApiTest(unittest.TestCase):
    def test_english_and_chinese_readmes_name_the_same_primary_roles(self):
        english = (ROOT / "NDNSF-DistributedInference/README.md").read_text()
        chinese = (ROOT / "NDNSF-DistributedInference/README_ch.md").read_text()
        for document in (english, chinese):
            primary = document.split("(Spec 116)")[0].split("（Spec 116）")[0]
            for name in ("Runtime", "User", "RequestHandle", "User.request"):
                self.assertIn(f"`{name}`", primary)
            self.assertIn("python3 examples/python/NDNSF-DistributedInference/spec116_user_api.py", primary)
            self.assertIn("--config /path/to/requester.json", primary)
            self.assertIn('model = user.prepare("default", timeout_s=60)', document)

    def test_readmes_do_not_direct_callers_to_retired_entry_points(self):
        for relative in ("README.md", "README_ch.md", "NDNSF-DistributedInference/README.md",
                         "NDNSF-DistributedInference/README_ch.md",
                         "examples/python/NDNSF-DistributedInference/README.md"):
            with self.subTest(document=relative):
                document = (ROOT / relative).read_text()
                self.assertIn("User.request", document)
                for retired in ("application.request_preplanned(", "deploy_plan(", "invoke_plan(",
                                "preflight_plan(", "infer_deployed_service(", "distributed_inference(",
                                "APPClient", "APPProvider.from_config("):
                    self.assertNotIn(retired, document)

    def test_text_example_submits_once_and_drains_native_runtime(self):
        path = ROOT / "examples/python/NDNSF-DistributedInference/spec116_user_api.py"
        spec = importlib.util.spec_from_file_location("spec116_user_api", path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        runtime = MagicMock()
        runtime.__enter__.return_value = runtime
        user = runtime.user.return_value
        request = user.request.return_value
        value = module.api.Input.text("Explain NDN in one sentence.")
        options = module.api.RequestOptions()
        with tempfile.TemporaryDirectory() as root:
            config = Path(root) / "requester.json"
            config.touch()
            with patch.object(module.api, "Runtime") as runtime_type:
                runtime_type.open.return_value = runtime
                self.assertIs(module.run(config, value, options, model_key="toy"),
                              request.result.return_value)
                configured = runtime_type.open.call_args.args[0]
                self.assertEqual(configured.native_config_path, str(config))
        user.prepare.assert_called_once_with("toy", timeout_s=60)
        user.request.assert_called_once_with(user.prepare.return_value, value, options=options)
        request.result.assert_called_once_with()
        request.cancel.assert_not_called()
        runtime.__exit__.assert_called_once_with(None, None, None)


if __name__ == "__main__":
    unittest.main()
