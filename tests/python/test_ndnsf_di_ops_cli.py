from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

from ndnsf_distributed_inference.ops.cli import main


class OpsCliTest(unittest.TestCase):
    def test_retired_commands_do_not_create_a_journal(self):
        retired = ("request", "validate", "resolve", "plan", "apply", "status", "wait",
                   "rollback", "drain", "delete")
        with tempfile.TemporaryDirectory() as root:
            state = Path(root) / "state"
            for command in retired:
                with self.subTest(command=command), contextlib.redirect_stderr(io.StringIO()) as errors:
                    with self.assertRaises(SystemExit) as exit_status:
                        main([command, str(state)])
                    self.assertEqual(exit_status.exception.code, 2)
                    self.assertIn(f"invalid choice: '{command}'", errors.getvalue())
            self.assertFalse(state.exists())

    def test_help_does_not_import_application_or_native_runtime(self):
        package_root = Path(__file__).resolve().parents[2] / "NDNSF-DistributedInference"
        code = """
import importlib.abc
import sys

class RejectRuntime(importlib.abc.MetaPathFinder):
    def find_spec(self, fullname, path=None, target=None):
        if (fullname.startswith('ndnsf_distributed_inference.app_sdk') or
                fullname in {'ndnsf', '_ndnsf'}):
            raise AssertionError('unexpected runtime import: ' + fullname)

sys.meta_path.insert(0, RejectRuntime())
from ndnsf_distributed_inference.ops.cli import main
main(['--help'])
"""
        with tempfile.TemporaryDirectory() as root:
            result = subprocess.run(
                [sys.executable, "-c", code], cwd=root,
                env={**os.environ, "PYTHONPATH": str(package_root)},
                capture_output=True, text=True,
            )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("usage: ndnsf-di", result.stdout)

    def test_cluster_check_still_routes_to_deployment_validation(self):
        result = {"status": "CONFIGURATION_CHECKED"}
        with mock.patch("ndnsf_distributed_inference.ops.deployment_config.check_deployment",
                        return_value=result) as check, contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(main(["cluster", "check", "--config", "deployment.json"]), 0)
        check.assert_called_once_with("deployment.json")
        self.assertEqual(json.loads(output.getvalue()), result)


if __name__ == "__main__":
    unittest.main()
