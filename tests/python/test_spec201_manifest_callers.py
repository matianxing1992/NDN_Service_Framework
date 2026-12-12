"""SDK caller wiring with mock metadata; native name checks use Core oracle."""
from types import SimpleNamespace
import tempfile
import unittest
from unittest import mock

from ndnsf import parse_large_data_reference_payload
from ndnsf_distributed_inference.artifact_deployment import (
    ExecutionArtifactSpec, publish_execution_artifact_spec)
from ndnsf_distributed_inference.client import ArtifactPublisher, _artifact_fingerprint
from ndnsf_distributed_inference.app_sdk.facades import DeploymentMaterials, InferencePlanBuilder
from publication_fixture import publication_result
from ndnsf_distributed_inference.naming import canonical_name_uri, parse_producer_data_name
from ndnsf_distributed_inference.plan import ArtifactSpec, NDNSF_DI_READINESS_SCOPE


def model_artifact(payload, filename, model_name="model"):
    return ArtifactSpec("model", payload, filename, content_name={
        "kind": "model-file", "label": "canonical-source",
        "model_name": model_name, "model_identity": "a" * 64,
    }).to_ndnsf_artifact()


class User:
    def __init__(self, legacy=False):
        self.calls = []
        self.options = []
        self.legacy = legacy

    def publish_encrypted_large_data(self, service, payload, **kwargs):
        self.options.append(kwargs)
        result = publication_result(payload, service, label=kwargs["object_label"],
                                    content_name=kwargs.get("content_name"))
        if self.legacy:
            result.manifest_name = ""
        self.calls.append((bytes(payload), result))
        return result


class ManifestCallerTest(unittest.TestCase):
    def test_service_facade_requires_and_uses_explicit_local_model_context(self):
        artifact = SimpleNamespace(role="worker", path="/does-not-exist",
                                   artifact_name="model", filename="model.bin", kind="model",
                                   backend="onnx", metadata={})
        policy = SimpleNamespace(name="/inference", model_name="model",
                                 artifacts=(artifact,), dependencies=())
        facade = DeploymentMaterials.__new__(DeploymentMaterials)
        facade.deployment = SimpleNamespace(service_policy=lambda service: policy)
        facade._service_runtimes = {}
        with self.assertRaisesRegex(ValueError, "explicit ArtifactSpec"):
            facade.service_plan("/inference")
        owned = ArtifactSpec("model", b"abc", "model.bin",
                             content_name=model_artifact(b"x", "model.bin")["content_name"])
        local = {"worker": owned}
        plan = facade.service_plan("/inference", local_artifacts=local)
        self.assertEqual(plan.roles[0].model_artifact.payload, b"abc")
        self.assertEqual(dict(plan.roles[0].model_artifact.content_name), dict(owned.content_name))
        runner_only = facade.service_plan(
            "/inference", local_artifacts=local,
            artifact_references={"worker": {"runner": {}}})
        self.assertEqual(runner_only.roles[0].model_artifact.payload, b"abc")
        wrong = ArtifactSpec("model", b"abc", "model.bin",
                             content_name=model_artifact(b"x", "model.bin", "wrong-model")["content_name"])
        with self.assertRaisesRegex(ValueError, "incompatible model context"):
            facade.service_plan("/inference", local_artifacts={"worker": wrong})
        user = User()
        user.start = mock.Mock()
        user.stop = mock.Mock()
        publisher = ArtifactPublisher(user)
        self.addCleanup(publisher.shutdown)
        references = publisher._published_plan_references(plan, freshness_ms=33000)
        again = facade.service_plan("/inference", local_artifacts=local)
        self.assertIs(publisher._published_plan_references(again, freshness_ms=33000), references)
        self.assertEqual(len(user.calls), 3)
        model, manifest, key = user.calls
        self.assertIn(model[1].manifest_name.encode(), manifest[0])
        self.assertEqual(len(key[0]), 32)
        self.assertEqual(model[0], owned.payload)
        self.assertEqual(user.options[0]["content_name"], dict(owned.content_name))
        self.assertEqual(user.options[0]["freshness_ms"], 33000)
        self.assertEqual(references.artifact_data_names, {"worker": manifest[1].manifest_name})
        self.assertEqual(references.scope_key_data_names,
                         {NDNSF_DI_READINESS_SCOPE: key[1].manifest_name})

    def test_application_builder_forwards_owned_model_metadata_to_publisher(self):
        for grid in (False, True):
            user = User()
            client = ArtifactPublisher.__new__(ArtifactPublisher)
            client.user = user
            fields = model_artifact(b"x", "model.bin")["content_name"]
            builder = InferencePlanBuilder(service="/inference", model_name="model")
            options = dict(model=b"abc", filename="model.bin", content_name=fields)
            if grid:
                builder.add_grid_part(stage=0, shard=0, **options)
            else:
                builder.add_part(role="worker", **options)
            fields["model_name"] = "changed-after-admission"
            plan = builder.build()
            self.assertEqual(plan.roles[0].model_artifact.content_name["model_name"], "model")
            client.publish_plan_artifacts(plan)
            self.assertEqual(user.calls[0][0], b"abc")
            self.assertEqual(user.options[0]["content_name"]["model_name"], "model")
            spec = ExecutionArtifactSpec.from_bytes(user.calls[-1][0])
            self.assertEqual(spec.artifacts[0].data_name, user.calls[0][1].manifest_name)

    def test_application_builder_rejects_bad_semantic_fields(self):
        builder = InferencePlanBuilder(service="/inference", model_name="model")
        builder.add_part(role="worker", model=b"abc",
                         content_name={"kind": "model-file", "label": "model"})
        with self.assertRaises(ValueError):
            builder.build()

    def test_service_manifest_passes_material_identity_to_core(self):
        user = User()
        payload = b"service deployment descriptor"
        facade = SimpleNamespace(
            _client=SimpleNamespace(user=user),
            deployment=SimpleNamespace(
                services=[SimpleNamespace(name="/inference")],
                service_manifest_payload=lambda: payload))
        result = DeploymentMaterials.publish_service_manifest(facade)
        self.assertEqual(user.options[0]["content_name"],
                         {"kind": "material", "label": "service-manifest"})
        self.assertEqual(user.calls[0][0], payload)
        parsed = parse_producer_data_name(result.data_prefix, "/encrypted")
        self.assertIsNotNone(parsed)
        self.assertEqual((parsed.name_space, parsed.category), ("NDNSF-DI", "material"))

    def test_whole_files_use_core_segmentation_and_exact_manifests(self):
        user = User()
        result = publish_execution_artifact_spec(
            user, "/inference", role="worker", backend="onnx",
            artifacts={"large": model_artifact(b"abcdefg", "large.bin"),
                       "small": model_artifact(b"x", "small.bin")},
            max_artifact_chunk_size=3)
        spec = ExecutionArtifactSpec.from_bytes(user.calls[-1][0])
        self.assertIs(result, user.calls[-1][1])
        self.assertEqual(user.options[-1]["content_name"],
                         {"kind": "material", "label": "execution-worker-spec"})
        parsed = parse_producer_data_name(result.data_prefix, "/encrypted")
        self.assertEqual((parsed.name_space, parsed.category), ("NDNSF-DI", "material"))
        self.assertEqual(len(user.calls), 3)
        self.assertEqual(user.calls[0][0], b"abcdefg")
        self.assertEqual(spec.artifacts[0].chunks, [])
        self.assertEqual(spec.artifacts[0].data_name, user.calls[0][1].manifest_name)
        self.assertEqual(spec.artifacts[1].data_name, user.calls[1][1].manifest_name)
        self.assertEqual(spec.artifacts[1].large_data_reference["dataName"],
                         user.calls[1][1].manifest_name)
        self.assertEqual(user.options[0]["content_name"]["kind"], "model-file")

    def test_invalid_later_model_prevents_all_publication(self):
        for invalid in ((b"x", "model.bin", "model"),
                        {**model_artifact(b"x", "model.bin"),
                         "content_name": {"kind": "material", "label": "x"}}):
            user = User()
            with self.assertRaises(ValueError):
                publish_execution_artifact_spec(
                    user, "/inference", role="worker", backend="onnx",
                    artifacts={"config": (b"c", "config.json", "config"), "model": invalid})
            self.assertEqual(user.calls, [])
            self.assertEqual(user.options, [])

    def test_artifact_metadata_and_payload_are_owned(self):
        payload = bytearray(b"abc")
        fields = model_artifact(b"x", "model.bin")["content_name"]
        artifact = ArtifactSpec("model", payload, "model.bin", content_name=fields)
        payload[0] = 0
        fields["model_name"] = "other"
        self.assertEqual(artifact.payload, b"abc")
        self.assertEqual(artifact.content_name["model_name"], "model")
        with self.assertRaises(TypeError):
            artifact.content_name["model_name"] = "other"
        copied = artifact.to_ndnsf_artifact()
        copied["content_name"]["model_name"] = "other"
        self.assertEqual(artifact.content_name["model_name"], "model")

    def test_fingerprint_distinguishes_semantic_context_for_identical_bytes(self):
        fields = model_artifact(b"x", "model.bin")["content_name"]
        first = ArtifactSpec("model", b"same", "model.bin", content_name=fields)
        second = ArtifactSpec("model", b"same", "model.bin",
                              content_name={**fields, "model_identity": "b" * 64})
        self.assertNotEqual(_artifact_fingerprint(first), _artifact_fingerprint(second))
        layer = {**fields, "kind": "artifact-file", "artifact_kind": "stage",
                 "coordinate": "layers=0-1", "profile_identity": "c" * 64}
        first = ArtifactSpec("model", b"same", "model.bin", content_name=layer)
        for changes in ({"coordinate": "layers=2-3"}, {"profile_identity": "d" * 64}):
            second = ArtifactSpec("model", b"same", "model.bin", content_name={**layer, **changes})
            self.assertNotEqual(_artifact_fingerprint(first), _artifact_fingerprint(second))
    def test_client_scope_keys_use_exact_manifests(self):
        user = User()
        client = ArtifactPublisher.__new__(ArtifactPublisher)
        client.user = user
        names = client.publish_scope_keys_for_scopes("/inference", {"one": ["worker"]})
        self.assertEqual(names["one"], user.calls[-1][1].manifest_name)
        plan = SimpleNamespace(service="/inference", key_scopes=lambda: ("two",))
        names = client.publish_scope_keys(plan)
        self.assertEqual(names["two"], user.calls[-1][1].manifest_name)

    def test_client_plan_and_facade_input_use_exact_manifests(self):
        user = User()
        client = ArtifactPublisher.__new__(ArtifactPublisher)
        client.user = user
        role = SimpleNamespace(
            role="worker", backend="onnx", metadata={},
            runtime=SimpleNamespace(name="onnx", entrypoint="main"),
            artifacts=lambda: {"model": model_artifact(b"abc", "model.bin")})
        plan = SimpleNamespace(service="/inference", roles=(role,), model_name="model", metadata={})
        self.assertEqual(client.publish_plan_artifacts(plan)["worker"],
                         user.calls[-1][1].manifest_name)
        self.assertEqual(user.options[0]["content_name"]["model_name"], plan.model_name)
        user.calls.clear()
        user.options.clear()
        plan.model_name = "different-model"
        plan.metadata = {"model": "model"}
        role.metadata = {"model": "model"}
        with self.assertRaisesRegex(ValueError, "expected model"):
            client.publish_plan_artifacts(plan)
        self.assertEqual(user.calls, [])
        result = publication_result(b"input", "/inference")
        actual_facade = SimpleNamespace(_client=SimpleNamespace(user=user))
        DeploymentMaterials.publish_large_payload(actual_facade, "/inference", b"input",
                                       object_label="image")
        self.assertEqual(user.options[-1]["content_name"], {
            "kind": "input", "label": "image", "input_kind": "application"})
        facade = SimpleNamespace(publish_large_payload=lambda *args, **kwargs: result)
        wire = DeploymentMaterials.publish_large_payload_reference(facade, "/inference", b"input")
        self.assertEqual(canonical_name_uri(parse_large_data_reference_payload(wire).data_name),
                         canonical_name_uri(result.manifest_name))

    def test_incomplete_binding_metadata_does_not_fall_back_to_data_prefix(self):
        user = User(legacy=True)
        client = ArtifactPublisher.__new__(ArtifactPublisher)
        client.user = user
        with self.assertRaisesRegex(ValueError, "canonical manifest"):
            client.publish_scope_keys_for_scopes("/inference", {"one": ["worker"]})
        with self.assertRaisesRegex(ValueError, "canonical manifest"):
            publish_execution_artifact_spec(user, "/inference", role="worker", backend="onnx",
                                            artifacts={"model": model_artifact(b"x", "model.bin")})


if __name__ == "__main__":
    unittest.main()
