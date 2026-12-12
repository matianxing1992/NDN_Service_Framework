from __future__ import annotations

import ast
import importlib
from pathlib import Path
import unittest
from unittest import mock
import tempfile
from types import SimpleNamespace


ROOT = Path(__file__).resolve().parents[2]

from ndnsf_distributed_inference.app_sdk import (
    InfrastructureAllocationHandle, RuntimeAllocationHandoff,
)
from ndnsf_distributed_inference.app_sdk.deployment import APPDeployment
from ndnsf_distributed_inference.app_sdk.engine import DistributedInferenceEngine
from ndnsf_distributed_inference.app_sdk.provider import APPProvider
from ndnsf_distributed_inference.app_sdk.runtime_journal import (
    FileRequestEnvelopeKeyProvider, RequestEnvelopeKey, RuntimeJournalKeyError,
    RuntimeJournalUnsafeRootError, StaticRequestEnvelopeKeyProvider,
)
from ndnsf_distributed_inference.app_sdk.client import RequestJournal
from ndnsf_distributed_inference.app_sdk.facades import (
    DeploymentMaterials,
)
from ndnsf_distributed_inference.planner.defaults import DefaultOptimizationSuite
from ndnsf_distributed_inference.sdk import RunnerAdapterRegistry, ObserverRegistry


class AppSdkCompatibilityTest(unittest.TestCase):
    def test_journal_key_provider_has_an_explicit_historical_owner(self):
        from ndnsf_distributed_inference import app_sdk

        self.assertFalse(hasattr(app_sdk, "FileRequestEnvelopeKeyProvider"))
        self.assertEqual(
            FileRequestEnvelopeKeyProvider.__module__,
            "ndnsf_distributed_inference.app_sdk.runtime_journal",
        )

    def test_production_factories_require_persistent_root_and_owner_key(self):
        network_client = SimpleNamespace(
            deployment=SimpleNamespace(user="/test/requester"),
            optimization_engine=object(), shutdown=mock.Mock(),
        )
        network_deployment = SimpleNamespace(deployment=object())
        provider = StaticRequestEnvelopeKeyProvider(
            RequestEnvelopeKey("owner-v1", b"k" * 32))
        with mock.patch(
                "ndnsf_distributed_inference.app_sdk.facades.DeploymentMaterials.from_config",
                return_value=network_client), mock.patch(
                "ndnsf_distributed_inference.app_sdk.facades.APPDeployment.from_config",
                return_value=network_deployment):
            with self.assertRaisesRegex(
                    RuntimeJournalUnsafeRootError, "persistent state root"):
                RequestJournal.from_config("policy.yaml")
            with self.assertRaisesRegex(
                    RuntimeJournalUnsafeRootError, "persistent state root"):
                APPDeployment.from_config("policy.yaml")
            with tempfile.TemporaryDirectory(dir="/tmp") as state_root:
                with self.assertRaisesRegex(RuntimeJournalUnsafeRootError, "volatile"):
                    RequestJournal.from_config(
                        "policy.yaml", state_root=state_root, envelope_key_provider=provider)
                network_client.shutdown.assert_called_once_with()
                with mock.patch(
                        "ndnsf_distributed_inference.app_sdk.runtime_journal._is_volatile_state_root",
                        return_value=False):
                    with self.assertRaisesRegex(RuntimeJournalKeyError, "key provider"):
                        RequestJournal.from_config("policy.yaml", state_root=state_root)
                    client = RequestJournal.from_config(
                        "policy.yaml", state_root=state_root, envelope_key_provider=provider)
                    deployment = APPDeployment.from_config("policy.yaml", state_root=state_root)

        self.assertIsInstance(client, RequestJournal)
        self.assertIsInstance(deployment, APPDeployment)

    def test_canonical_app_types_own_network_factory_adaptation(self):
        network_client = SimpleNamespace(
            deployment=SimpleNamespace(user="/test/requester"),
            optimization_engine=object(),
            shutdown=mock.Mock(return_value=None),
        )
        network_provider = SimpleNamespace(
            deployment=object(),
            roles_for_service=mock.Mock(return_value=["/role/0"]),
            stop=mock.Mock(return_value=0),
        )
        network_deployment = SimpleNamespace(
            deployment=object(),
            roles_for_service=mock.Mock(return_value=["/role/0"]),
        )
        with tempfile.TemporaryDirectory() as state_root, \
                mock.patch(
                    "ndnsf_distributed_inference.app_sdk.facades.DeploymentMaterials.from_config",
                    return_value=network_client,
                ), mock.patch(
                    "ndnsf_distributed_inference.app_sdk.facades.APPProvider.from_config",
                    return_value=network_provider,
                ), mock.patch(
                    "ndnsf_distributed_inference.app_sdk.facades.APPDeployment.from_config",
                    return_value=network_deployment,
                ):
            client = RequestJournal.from_config(
                "policy.yaml",
                state_root=state_root,
                test_only_allow_ephemeral_state_root=True,
            )
            provider = APPProvider.from_config("policy.yaml")
            deployment = APPDeployment.from_config(
                "policy.yaml",
                state_root=state_root,
                test_only_allow_ephemeral_state_root=True,
            )

        self.assertIsInstance(client, RequestJournal)
        self.assertIsInstance(provider, APPProvider)
        self.assertIsInstance(deployment, APPDeployment)
        self.assertIs(client.deployment, network_client.deployment)
        network_client.deploy_plan = mock.Mock()
        self.assertFalse(hasattr(client, "deploy_plan"))
        self.assertFalse(hasattr(client, "prepare_session"))
        network_client.deploy_plan.assert_not_called()
        self.assertEqual(provider.roles_for_service("/service"), ["/role/0"])
        self.assertEqual(deployment.roles_for_service("/service"), ["/role/0"])

    def test_maintained_examples_do_not_import_internal_network_facades(self):
        offenders = []
        for base in (ROOT / "Experiments", ROOT / "examples/python"):
            for path in base.rglob("*.py"):
                if "build" in path.parts:
                    continue
                text = path.read_text(encoding="utf-8")
                if "ndnsf_distributed_inference.app_sdk.facades" in text:
                    offenders.append(str(path.relative_to(ROOT)))
        self.assertEqual(offenders, [])

    def test_legacy_controller_module_and_exports_are_retired(self):
        with self.assertRaises(ModuleNotFoundError) as error:
            importlib.import_module("ndnsf_distributed_inference.app_sdk.controller")
        self.assertEqual(error.exception.name, "ndnsf_distributed_inference.app_sdk.controller")
        for module in ("app_sdk", "app_sdk.facades"):
            facade = importlib.import_module(f"ndnsf_distributed_inference.{module}")
            for name in ("APPController", "DistributedInferenceController"):
                self.assertFalse(hasattr(facade, name), f"{module}.{name}")


    def test_maintained_runtime_callers_do_not_import_retired_owners(self):
        for base in (ROOT / "Experiments", ROOT / "examples/python"):
            for path in base.rglob("*.py"):
                if "build" in path.parts:
                    continue
                text = path.read_text(encoding="utf-8")
                retired = ("APPController", "DistributedInferenceController", "APPClient",
                           "DistributedInferenceClient", "InferenceClient", "InferenceRequestHandle")
                if not any(name in text for name in retired):
                    continue
                tree = ast.parse(text, filename=str(path))
                references = []
                for node in ast.walk(tree):
                    if isinstance(node, ast.ImportFrom) and any(
                            alias.name in retired for alias in node.names):
                        references.append(node.module or "")
                    if (isinstance(node, ast.Constant)
                            and isinstance(node.value, str)
                            and any(("import " + name) in node.value for name in retired)
                            and "from ndnsf_distributed_inference" in node.value):
                        references.append(node.value)
                self.assertEqual(references, [], str(path))

    def test_public_facade_engine_suite_adapter_observer_construct(self):
        self.assertIsNotNone(DistributedInferenceEngine(DefaultOptimizationSuite()))
        self.assertIsNotNone(RunnerAdapterRegistry()); self.assertIsNotNone(ObserverRegistry())


    def test_legacy_inference_names_are_absent_from_app_sdk(self):
        app_sdk = importlib.import_module("ndnsf_distributed_inference.app_sdk")
        for name in ("APPClient", "InferenceClient", "InferenceRequestHandle", "RequestHandle"):
            self.assertNotIn(name, app_sdk.__all__)
            self.assertFalse(hasattr(app_sdk, name))


    def test_app_client_constructor_resolves_canonical_engine_and_defaults(self):
        client = DeploymentMaterials(object(), object())

        self.assertIsInstance(
            client.optimization_engine, DistributedInferenceEngine)
        self.assertIsInstance(
            client.optimization_engine.suite, DefaultOptimizationSuite)

    def test_explicit_plan_submission_is_retired_at_every_layer(self):
        from ndnsf_distributed_inference import api, client
        from ndnsf_distributed_inference.app_sdk import contracts

        from ndnsf_distributed_inference.app_sdk import client as signed, facades
        from ndnsf_distributed_inference.app_sdk.application import InferenceApplication
        self.assertFalse(hasattr(client, "DeploymentSession"))
        self.assertFalse(hasattr(client, "DistributedInferenceClient"))
        self.assertFalse(hasattr(facades, "APPClient"))
        for name in ("APPClient", "InferenceClient", "InferenceRequestHandle"):
            self.assertFalse(hasattr(signed, name), name)
        self.assertFalse(hasattr(InferenceApplication, "request_preplanned"))
        for name in ("InferenceRequestHandle", "RequestHandle"):
            self.assertFalse(hasattr(contracts, name))
        for cls in (RequestJournal, DeploymentMaterials, client.ArtifactPublisher):
            for method in ("distributed_inference", "async_distributed_inference", "submit",
                           "infer", "infer_async", "infer_many_async", "prepare_session",
                           "deploy_plan", "invoke_plan", "invoke_plan_async", "preflight_plan",
                           "infer_simple_service", "infer_simple_service_async",
                           "infer_deployed_service", "infer_deployed_service_async"):
                self.assertFalse(hasattr(cls, method), f"{cls}.{method}")
        self.assertTrue(callable(api.User.prepare))
        self.assertTrue(callable(api.User.request))

    def test_runtime_handoff_is_immutable_and_scheduler_state_is_distinct(self):
        digest = "sha256:" + "a" * 64
        handoff = RuntimeAllocationHandoff(
            digest, digest, digest, digest, digest, (digest,),
            ("prefill", "decode"), digest, digest, digest, digest)
        self.assertTrue(handoff.digest().startswith("sha256:"))
        handle = InfrastructureAllocationHandle(
            "spec110-slurm", handoff.digest(), "123", {"gpu": 2},
            {"gpu": 2}, "RUNNING")
        self.assertEqual(handle.scheduler_state, "RUNNING")
        with self.assertRaisesRegex(ValueError, "infrastructure"):
            InfrastructureAllocationHandle(
                "spec110-slurm", handoff.digest(), "123", {}, {}, "ACTIVE")


if __name__=="__main__": unittest.main()
