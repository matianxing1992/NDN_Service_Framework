from __future__ import annotations

from concurrent.futures import Future
from dataclasses import replace
from datetime import datetime, timedelta, timezone
import json
from types import SimpleNamespace
import tempfile
import unittest
from unittest import mock

from ndnsf import SignedAppDataResult
from ndnsf_distributed_inference.app_sdk.contracts import (
    DeploymentConstraints, DeploymentDefinitionRef, DeploymentHandleRef, DeploymentProgress,
    DeploymentRef, DeploymentStatus, InferenceOptions, ModelIntent, OptimizationObjective,
    RequestContract,
)
from ndnsf_distributed_inference.app_sdk.application import ApplicationDefinitionSigner
from ndnsf_distributed_inference.app_sdk.client import RequestJournal, _SignedRequests
from ndnsf_distributed_inference.app_sdk.coordinator import (
    InferenceCoordinator, decode_coordinator_request,
    encode_coordinator_request, encode_coordinator_response,
)
from ndnsf_distributed_inference.client import InferenceResult
from ndnsf_distributed_inference.app_sdk.contracts import DeploymentPlan
from ndnsf_distributed_inference.app_sdk.deployment import (
    DeploymentCatalog, NetworkDeploymentCatalogTransport,
)
from ndnsf_distributed_inference.app_sdk.runtime_journal import RuntimeJournal
from ndnsf_distributed_inference.app_sdk.status import RequestState
from test_ndnsf_di_user_journey import definition


class _SignedDataBusUser:
    def __init__(self, identity, records, hints=()):
        self.identity = identity
        self.requester_identity = identity
        self.records = records
        self.hints = list(hints)

    def publish_signed_app_data(self, name, payload, *, freshness_ms):
        from ndn.encoding import Name

        del freshness_ms
        prefix = Name.from_str(self.identity.rstrip("/") + "/NDNSF/DEPLOYMENT")
        if not Name.is_prefix(prefix, Name.from_str(name)):
            return SignedAppDataResult(False, error="wrong publisher prefix")
        self.records[name] = (self.identity, bytes(payload))
        return SignedAppDataResult(True, data_name=name)

    def fetch_signed_app_data(self, name, expected_signer, *, timeout_ms):
        from ndn.encoding import Name

        del timeout_ms
        value = self.records.get(name)
        if value is None:
            return SignedAppDataResult(False, error="not found")
        signer, payload = value
        if Name.from_str(signer) != Name.from_str(expected_signer):
            return SignedAppDataResult(False, error="signer mismatch")
        return SignedAppDataResult(
            True, data_name=name,
            signer_certificate=signer + "/KEY/test/issuer/v=1",
            payload=payload)

    def get_ndnsd_services(self):
        return [{"serviceMetaInfo": {"deployments": json.dumps(self.hints)}}]


class _CoordinatorLoopbackUser:
    def __init__(self):
        self.calls = []

    def _request_di_coordinator_async(self, service, provider, request_id, payload,
                                      ack_timeout_ms, timeout_ms, on_response, on_timeout):
        del on_timeout, ack_timeout_ms, timeout_ms
        definition_ref, input_payload, _, _, outer_id = (
            decode_coordinator_request(payload))
        assert request_id == outer_id
        assert provider == definition_ref.deployment_owner
        self.calls.append((service, definition_ref, input_payload, outer_id))
        result = InferenceResult(
            True, input_payload.upper(), "", "inner-request")
        on_response(SimpleNamespace(
            status=True,
            payload=encode_coordinator_response(result),
            error=""))


class _CoordinatorClient:
    def __init__(self):
        self.calls = []

    def _request_as_coordinator(self, definition, **kwargs):
        self.calls.append((definition, kwargs))
        revision = definition.definition_digest
        progress = DeploymentProgress(
            request_id="inner", attempt=1, revision=revision,
            role="prefill", provider="/provider/a",
            operation_id="prepare:prefill", phase="READY",
            sequence=6, progress=1.0)
        return SimpleNamespace(
            ref=SimpleNamespace(
                request_id="inner", revision=revision, attempt_epoch=1),
            status=lambda: RequestState.COMPLETED,
            deployment_status=lambda: DeploymentStatus(
                "READY", revision, (progress,), "sha256:" + "8" * 64, 1),
            result=lambda **ignored: InferenceResult(
                True, bytes(kwargs["input"]).upper(), "", "inner"))


class DeploymentCatalogTest(unittest.TestCase):
    def test_signed_local_request_requires_prepared_model_without_legacy_fallback(self):
        with tempfile.TemporaryDirectory() as root:
            signer = ApplicationDefinitionSigner.generate("/app/creator")
            core = RequestJournal(RuntimeJournal.for_test(root, "local-requester"),
                                  requester_identity=signer.application_identity)
            catalog = DeploymentCatalog(owner_identity=core.requester_identity, journal=core.journal)
            catalog.authorize_application(signer.application_identity, signer.key_id, signer.public_key)
            client = _SignedRequests(core, deployments=catalog)
            ref = catalog.publish_definition(definition(signer))
            with self.assertRaisesRegex(RuntimeError, "NATIVE_COORDINATOR_SERVICE_MISMATCH"):
                client._request_impl(ref, input=b"hello", timeout=timedelta(seconds=2))
            self.assertFalse(any(row["kind"] == "request-handle" for row in core.journal.records()))

    def test_on_demand_discovery_returns_typed_signed_reference(self):
        with tempfile.TemporaryDirectory() as root:
            journal = RuntimeJournal.for_test(root, "requester")
            catalog = DeploymentCatalog(owner_identity="/requester", journal=journal)
            signer = ApplicationDefinitionSigner.generate("/app/creator")
            catalog.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            value = definition(signer)
            ref = catalog.publish_definition(value)
            self.assertIsInstance(ref, DeploymentDefinitionRef)
            summary = catalog.discover(service=value.service)
            self.assertEqual(len(summary), 1)
            self.assertEqual(summary[0].state, "ON_DEMAND")
            self.assertEqual(summary[0].deployment, ref)
            resolved, revision = catalog.resolve_definition(ref)
            self.assertEqual(resolved, value)
            self.assertTrue(revision.startswith("sha256:"))

    def test_forged_hint_and_restart_fail_closed_or_rebind_exactly(self):
        with tempfile.TemporaryDirectory() as root:
            journal = RuntimeJournal.for_test(root, "requester")
            catalog = DeploymentCatalog(owner_identity="/requester", journal=journal)
            signer = ApplicationDefinitionSigner.generate("/app/creator")
            catalog.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            value = definition(signer)
            ref = catalog.publish_definition(value)
            with self.assertRaises(ValueError):
                catalog.resolve_definition(replace(ref, coordinator_service="/attacker"))
            with self.assertRaises(ValueError):
                catalog.resolve_definition(replace(
                    ref, record_name=ref.record_name + "/alias"))
            with self.assertRaises(ValueError):
                catalog.resolve_definition(replace(
                    ref, expires_at="2099-01-01T00:00:00+00:00"))

            restored = DeploymentCatalog(
                owner_identity="/requester",
                journal=RuntimeJournal.for_test(root, "requester"))
            restored.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            self.assertEqual(restored.resolve_definition(ref)[0], value)

    def test_self_signed_but_unauthorized_definition_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            catalog = DeploymentCatalog(
                owner_identity="/requester",
                journal=RuntimeJournal.for_test(root, "requester"))
            signer = ApplicationDefinitionSigner.generate("/attacker")
            with self.assertRaises(PermissionError):
                catalog.publish_definition(definition(signer))

    def test_remote_on_demand_hint_fetches_exact_signed_definition(self):
        with tempfile.TemporaryDirectory() as root:
            records = {}
            signer = ApplicationDefinitionSigner.generate("/app/creator")
            value = definition(signer)
            creator_transport = NetworkDeploymentCatalogTransport(
                _SignedDataBusUser(value.deployment_owner, records))
            creator = DeploymentCatalog(
                owner_identity=value.deployment_owner,
                journal=RuntimeJournal.for_test(root, "creator"),
                definition_publisher=creator_transport.publish_definition)
            creator.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            ref = creator.publish_definition(value)

            hint = {
                "applicationIdentity": value.application_identity,
                "deploymentOwner": value.deployment_owner,
                "coordinatorService": value.coordinator_service,
                "deploymentId": value.deployment_id,
                "serviceName": value.service,
                "definitionRecordName": ref.record_name,
                "definitionRecordDigest": ref.definition_digest,
                "expiresAt": ref.expires_at,
                "signerKeyId": ref.signer_key_id,
            }
            remote_user = _SignedDataBusUser("/remote/requester", records, [hint])
            transport = NetworkDeploymentCatalogTransport(remote_user)
            remote = DeploymentCatalog(
                owner_identity="/remote/requester",
                journal=RuntimeJournal.for_test(root, "remote"),
                definition_fetcher=transport.fetch_definition,
                activation_fetcher=transport.fetch_activation,
                discovery_hints=transport.discovery_hints)
            self.assertEqual(remote.discover(service=value.service), ())
            remote.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            values = remote.discover(service=value.service)
            self.assertEqual(len(values), 1)
            self.assertEqual(values[0].state, "ON_DEMAND")
            self.assertEqual(remote.resolve_definition(values[0].deployment)[0], value)

            remote_user.hints = [{**hint, "coordinatorService": "/attacker"}]
            isolated = DeploymentCatalog(
                owner_identity="/remote/requester",
                definition_fetcher=transport.fetch_definition,
                activation_fetcher=transport.fetch_activation,
                discovery_hints=transport.discovery_hints)
            isolated.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            self.assertEqual(isolated.discover(service=value.service), ())

    def test_remote_active_requires_owner_signed_activation_and_exact_revision(self):
        with tempfile.TemporaryDirectory() as root:
            records = {}
            signer = ApplicationDefinitionSigner.generate("/app/creator")
            value = definition(signer)
            creator_transport = NetworkDeploymentCatalogTransport(
                _SignedDataBusUser(value.deployment_owner, records))
            creator = DeploymentCatalog(
                owner_identity=value.deployment_owner,
                definition_publisher=creator_transport.publish_definition)
            creator.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            ref = creator.publish_definition(value)
            revision = DeploymentPlan.resolve(value).plan_digest
            owner_user = _SignedDataBusUser(value.deployment_owner, records)
            owner_transport = NetworkDeploymentCatalogTransport(owner_user)
            owner = DeploymentCatalog(
                owner_identity=value.deployment_owner,
                definition_fetcher=owner_transport.fetch_definition,
                activation_publisher=owner_transport.publish_activation)
            owner.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            owner.resolve_definition(ref)
            active_ref = owner.publish_activation(
                value, DeploymentStatus(
                    "ACTIVE", revision, (), "sha256:" + "a" * 64, 1))
            activation_name = active_ref.activation_record_name
            activation_digest = active_ref.activation_record_digest
            hint = {
                "applicationIdentity": value.application_identity,
                "deploymentOwner": value.deployment_owner,
                "coordinatorService": value.coordinator_service,
                "deploymentId": value.deployment_id,
                "serviceName": value.service,
                "definitionRecordName": ref.record_name,
                "definitionRecordDigest": ref.definition_digest,
                "expiresAt": ref.expires_at,
                "signerKeyId": ref.signer_key_id,
                "activationRecordName": activation_name,
                "activationRecordDigest": activation_digest,
            }
            remote_user = _SignedDataBusUser("/remote/requester", records, [hint])
            transport = NetworkDeploymentCatalogTransport(remote_user)
            remote = DeploymentCatalog(
                owner_identity="/remote/requester",
                journal=RuntimeJournal.for_test(root, "remote-active"),
                definition_fetcher=transport.fetch_definition,
                activation_fetcher=transport.fetch_activation,
                discovery_hints=transport.discovery_hints)
            remote.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            values = remote.discover(service=value.service)
            self.assertEqual(len(values), 1)
            self.assertEqual(values[0].state, "ACTIVE")
            self.assertIsInstance(values[0].deployment, DeploymentRef)
            handle = remote.get(values[0].deployment)
            self.assertEqual(handle.status().state, "ACTIVE")
            restored = DeploymentCatalog(
                owner_identity="/remote/requester",
                journal=RuntimeJournal.for_test(root, "remote-active"))
            rebound = restored.get(values[0].deployment)
            self.assertEqual(rebound.status().state, "ACTIVE")
            self.assertEqual(
                restored.resolve_definition(values[0].deployment)[0], value)

            expired = replace(
                active_ref,
                expires_at=(datetime.now(timezone.utc) -
                            timedelta(seconds=1)).isoformat())
            key = (value.deployment_id, revision)
            remote._active_refs[key] = expired
            with self.assertRaises(ValueError):
                remote.resolve_definition(expired)
            self.assertEqual(remote.discover(service=value.service)[0].state,
                             "ON_DEMAND")
            self.assertEqual(remote.status(DeploymentHandleRef(
                value.deployment_id, revision, 1, value.deployment_owner,
                "journal:test", "sha256:" + "f" * 64)).state, "INACTIVE")

            # Restore the live ACTIVE value before publishing its revocation.
            remote._active_refs[key] = active_ref
            remote._statuses[key] = DeploymentStatus(
                "ACTIVE", revision, (), "sha256:" + "a" * 64, 1)

            owner.revoke_activation(value)
            revoked = owner._activation_records[(value.deployment_id, revision)]
            remote_user.hints = [{
                **hint,
                "activationRecordName": revoked.record_name,
                "activationRecordDigest": revoked.digest(),
            }]
            revoked_values = remote.discover(service=value.service)
            self.assertEqual(revoked_values, ())
            with self.assertRaises(PermissionError):
                remote.resolve_definition(ref)

            # Replaying the older ACTIVE hint cannot cross the revocation fence.
            remote_user.hints = [hint]
            replayed = remote.discover(service=value.service)
            self.assertEqual(replayed, ())

            restarted = DeploymentCatalog(
                owner_identity="/remote/requester",
                journal=RuntimeJournal.for_test(root, "remote-active"))
            self.assertEqual(restarted.discover(service=value.service), ())
            with self.assertRaises(PermissionError):
                restarted.resolve_definition(ref)

    def test_signed_revision_rollover_fences_previous_active_revision(self):
        with tempfile.TemporaryDirectory() as root:
            records = {}
            signer = ApplicationDefinitionSigner.generate("/app/creator")
            first = definition(signer)
            creator_transport = NetworkDeploymentCatalogTransport(
                _SignedDataBusUser(first.deployment_owner, records))
            creator = DeploymentCatalog(
                owner_identity=first.deployment_owner,
                definition_publisher=creator_transport.publish_definition)
            creator.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            first_ref = creator.publish_definition(first)
            first_revision = DeploymentPlan.resolve(first).plan_digest

            second = signer.define(
                deployment_id=first.deployment_id,
                deployment_owner=first.deployment_owner,
                service=first.service,
                model_intent=first.model_intent,
                artifacts=first.artifacts,
                request_contract=first.request_contract,
                objective=first.objective,
                constraints=first.constraints,
                optimization_profile=first.optimization_profile,
                metadata={"generation": 2},
                previous_revision=first_revision)
            second_ref = creator.publish_definition(second)
            second_revision = DeploymentPlan.resolve(second).plan_digest

            owner_transport = NetworkDeploymentCatalogTransport(
                _SignedDataBusUser(first.deployment_owner, records))
            journal = RuntimeJournal.for_test(root, "owner")
            owner = DeploymentCatalog(
                owner_identity=first.deployment_owner, journal=journal,
                definition_fetcher=owner_transport.fetch_definition,
                activation_publisher=owner_transport.publish_activation)
            owner.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            owner.resolve_definition(first_ref)
            active_first = owner.publish_activation(
                first, DeploymentStatus(
                    "ACTIVE", first_revision, (),
                    "sha256:" + "a" * 64, 1))
            owner.resolve_definition(second_ref)
            active_second = owner.publish_activation(
                second, DeploymentStatus(
                    "ACTIVE", second_revision, (),
                    "sha256:" + "b" * 64, 1))
            self.assertEqual(active_second.lifecycle_epoch, 2)
            rollover = owner._activation_records[
                (second.deployment_id, second_revision)]
            first_activation = owner._activation_records[
                (first.deployment_id, first_revision)]
            self.assertEqual(rollover.supersedes, first_activation.digest())
            with self.assertRaises(PermissionError):
                owner.resolve_definition(active_first)

            restarted = DeploymentCatalog(
                owner_identity=first.deployment_owner,
                journal=RuntimeJournal.for_test(root, "owner"))
            with self.assertRaises(PermissionError):
                restarted.resolve_definition(first_ref)
            self.assertEqual(
                restarted.resolve_definition(active_second)[1], second_revision)

    def test_catalog_builds_bounded_ndnsd_hints_without_granting_authority(self):
        with tempfile.TemporaryDirectory() as root:
            signer = ApplicationDefinitionSigner.generate("/app/creator")
            value = definition(signer)
            catalog = DeploymentCatalog(
                owner_identity="/app/creator",
                journal=RuntimeJournal.for_test(root, "creator"))
            catalog.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            ref = catalog.publish_definition(value)
            hint = catalog.discovery_hint(ref)
            self.assertEqual(hint["definitionRecordName"], ref.record_name)
            self.assertEqual(hint["definitionRecordDigest"], ref.definition_digest)
            self.assertEqual(hint["coordinatorService"], value.coordinator_service)
            self.assertNotIn("signature", hint)

            published = []
            provider = SimpleNamespace(publish_service_info=lambda *args: published.append(args))
            catalog.advertise(provider, ref, lifetime_seconds=17)
            self.assertEqual(published[0][0:2], (value.service, 17))
            payload = json.loads(published[0][2]["deployments"])
            self.assertEqual(payload, [hint])

    def test_remote_request_routes_to_bound_coordinator_not_local_policy(self):
        with tempfile.TemporaryDirectory() as root:
            signer = ApplicationDefinitionSigner.generate("/app/creator")
            value = definition(signer)
            user = _CoordinatorLoopbackUser()
            network = SimpleNamespace(
                service_user=user,
                encode_input=lambda *args, **kwargs: self.fail(
                    "remote input must not use requester-local deployment schema"))
            core = RequestJournal(
                RuntimeJournal.for_test(root, "remote-requester"),
                network_client=network,
                requester_identity="/remote/requester")
            catalog = DeploymentCatalog(
                owner_identity="/remote/requester", journal=core.journal)
            catalog.authorize_application(
                signer.application_identity, signer.key_id, signer.public_key)
            ref = catalog.publish_definition(value)
            client = _SignedRequests(core, deployments=catalog)
            request = client._request_impl(
                ref, input=b"hello", timeout=timedelta(seconds=2))
            self.assertEqual(request.result().payload, b"HELLO")
            self.assertEqual(len(user.calls), 1)
            service, observed_ref, observed_payload, outer_id = user.calls[0]
            self.assertEqual(service, value.coordinator_service)
            self.assertEqual(observed_ref, ref)
            self.assertEqual(observed_payload, b"hello")
            self.assertEqual(outer_id, request.ref.request_id)

    def test_coordinator_realizes_bound_reference_through_local_request_owner(self):
        signer = ApplicationDefinitionSigner.generate("/app/creator")
        value = definition(signer)
        ref = DeploymentCatalog(
            owner_identity="/app/creator",
            trusted_application_keys={
                (signer.application_identity, signer.key_id): signer.public_key,
            }).publish_definition(value)
        client = _CoordinatorClient()
        coordinator = InferenceCoordinator(client, value.coordinator_service)
        wire = encode_coordinator_request(
            ref, b"hello",
            deadline=datetime.now(timezone.utc) + timedelta(seconds=2),
            options=InferenceOptions(),
            outer_request_id="outer")
        response = coordinator.handle(wire)
        decoded = json.loads(response.decode())
        self.assertTrue(decoded["status"])
        self.assertEqual(client.calls[0][1]["coordinator_service"],
                         value.coordinator_service)

    def test_signed_coordinator_uses_pinned_native_requester_and_journal(self):
        signer = ApplicationDefinitionSigner.generate("/app/creator")
        schema = "sha256:" + "d" * 64
        value = signer.define(
            deployment_id="native", deployment_owner="/app/owner",
            service="/Native/Infer", model_intent=ModelIntent(("native-model",)),
            request_contract=RequestContract(schema, "application/octet-stream"),
            artifacts=(), objective=OptimizationObjective("latency"),
            constraints=DeploymentConstraints(), optimization_profile="default")
        with tempfile.TemporaryDirectory() as root:
            journal = RuntimeJournal.for_test(root, "owner")
            core = RequestJournal(journal, requester_identity="/app/owner")
            model = SimpleNamespace(
                service_name=value.service,
                manifest=SimpleNamespace(model_name="native-model", model_digest="sha256:" + "a" * 64),
                capabilities=SimpleNamespace(input_schema_json=json.dumps({"digest": schema})))
            admitted = []

            def native_submit(prepared, payload, *, options):
                from ndnsf_distributed_inference import api
                self.assertIs(prepared, model)
                self.assertIsInstance(payload, input_type)
                self.assertGreater(options.timeout_s, options.ack_timeout_s)
                self.assertTrue(options.enable_remote_cancellation)
                handle = SimpleNamespace(
                    id=f"/NDNSF/DI/REQUEST/{len(admitted)}",
                    application_request_id=options.application_request_id,
                    cancelled=[], detached=[])
                handle.cancel = lambda: handle.cancelled.append(True)

                def subscribe(callback):
                    handle.callback = callback
                    return SimpleNamespace(cancel=lambda: handle.detached.append(True))

                handle.on_completion = subscribe
                admitted.append(handle)
                return handle

            catalog = DeploymentCatalog(
                owner_identity="/app/owner", journal=journal,
                trusted_application_keys={
                    (signer.application_identity, signer.key_id): signer.public_key})
            ref = catalog.publish_definition(value)
            coordinator = InferenceCoordinator.from_prepared(
                value.coordinator_service, journal=core, deployments=catalog,
                user=SimpleNamespace(request=native_submit), model=model)
            client = coordinator.client

            unsupported = signer.define(
                deployment_id="unsupported-native-constraints",
                deployment_owner=value.deployment_owner, service=value.service,
                model_intent=value.model_intent, request_contract=value.request_contract,
                artifacts=(), objective=value.objective,
                constraints=DeploymentConstraints(minimum_providers=2),
                optimization_profile="default")
            cases = (
                (catalog.publish_definition(unsupported), InferenceOptions(),
                 "NATIVE_COORDINATOR_CONSTRAINTS_UNSUPPORTED"),
                (ref, InferenceOptions(metadata={"label": "requires-support"}),
                 "NATIVE_COORDINATOR_OPTIONS_UNSUPPORTED"),
                (ref, InferenceOptions(output_encoding="text/plain"),
                 "NATIVE_COORDINATOR_OPTIONS_UNSUPPORTED"),
            )
            for deployment, options, error in cases:
                with self.subTest(error=error, options=options):
                    with self.assertRaisesRegex(RuntimeError, error):
                        client._request_as_coordinator(
                            deployment, input=b"payload",
                            deadline=datetime.now(timezone.utc) + timedelta(seconds=5),
                            options=options, coordinator_service=value.coordinator_service)
            self.assertEqual(admitted, [])
            self.assertFalse(any(record["kind"] == "request-handle"
                                 for record in journal.records()))

            def submit():
                return client._request_as_coordinator(
                    ref, input=b"payload", deadline=datetime.now(timezone.utc) + timedelta(seconds=5),
                    options=InferenceOptions(), coordinator_service=value.coordinator_service)

            from ndnsf_distributed_inference import api
            input_type = api.Input
            with mock.patch.object(api, "Input", wraps=input_type) as encoder:
                request = submit()
                encoder.inline_bytes.assert_called_once_with(list(b"payload"))
            self.assertEqual(len(admitted), 1, list(request.events()))
            self.assertEqual(admitted[0].application_request_id, request.ref.request_id)
            admitted[0].callback(None, SimpleNamespace(
                request_id=admitted[0].id, payload=b"native result"))
            self.assertEqual(admitted[0].detached, [True])
            self.assertEqual(request.result().payload, b"native result")
            binding, = (record["payload"] for record in journal.records()
                        if record["kind"] == "request-wire-binding")
            self.assertEqual(binding["requestId"], request.ref.request_id)
            self.assertEqual(binding["nativeRequestId"], admitted[0].id)
            pending = submit()
            self.assertEqual(pending.cancel(), RequestState.CANCELLED)
            self.assertEqual(admitted[1].cancelled, [True])
            admitted[1].callback(None, SimpleNamespace(payload=b"late result"))
            self.assertEqual(pending.status(), RequestState.CANCELLED)
            self.assertEqual(admitted[1].detached, [True])
            self.assertFalse(core._network_futures)
            mismatched = submit()
            admitted[2].callback(None, SimpleNamespace(request_id="another", payload=b"other"))
            self.assertEqual(mismatched.status(), RequestState.FAILED)
            with self.assertRaises(RuntimeError):
                mismatched.result()
            model.service_name = "/wrong"
            with self.assertRaisesRegex(RuntimeError, "NATIVE_COORDINATOR_SERVICE_MISMATCH"):
                submit()
            model.service_name = value.service
            model.capabilities.input_schema_json = json.dumps({"digest": "other"})
            with self.assertRaisesRegex(RuntimeError, "NATIVE_COORDINATOR_REQUEST_CONTRACT_MISMATCH"):
                submit()
            model.capabilities.input_schema_json = json.dumps({"digest": schema})
            model.manifest.model_name = "different-model"
            with self.assertRaisesRegex(RuntimeError, "NATIVE_MODEL_IDENTITY_MISMATCH"):
                submit()
            self.assertEqual(len(admitted), 3)

    def test_coordinator_reports_signed_projection_before_final_response(self):
        signer = ApplicationDefinitionSigner.generate("/app/creator")
        value = definition(signer)
        ref = DeploymentCatalog(
            owner_identity="/app/creator",
            trusted_application_keys={
                (signer.application_identity, signer.key_id): signer.public_key,
            }).publish_definition(value)
        client = _CoordinatorClient()
        coordinator = InferenceCoordinator(client, value.coordinator_service)
        wire = encode_coordinator_request(
            ref, b"hello",
            deadline=datetime.now(timezone.utc) + timedelta(seconds=2),
            options=InferenceOptions(), outer_request_id="outer")

        class Context:
            def __init__(self):
                self.statuses = []
                self.response = b""

            role = "coordinator"
            local_provider = value.deployment_owner
            session_id = "/outer"
            assignment = SimpleNamespace(service=value.coordinator_service)

            def _coordinator_work_budget_ms(self):
                return 2000

            def _arm_coordinator_cancellation(self, digest):
                self.armed_digest = digest

            def _coordinator_cancellation_received(self):
                return False

            def report_operation_status(self, status):
                self.statuses.append(status)

            def publish_final_response(self, payload):
                self.response = bytes(payload)

        context = Context()
        coordinator.handle_collaboration(context, wire)
        self.assertEqual(len(context.statuses), 1)
        observed = context.statuses[0]
        self.assertEqual(observed.role, "coordinator")
        self.assertEqual(observed.request_id, "outer")
        details = json.loads(observed.details_payload.decode())
        self.assertEqual(details["state"], "READY")
        self.assertEqual(details["deploymentOwner"], value.deployment_owner)
        self.assertEqual(details["roles"][0]["phase"], "READY")
        self.assertEqual(details["roles"][0]["request_id"], "outer")
        self.assertEqual(json.loads(context.response)["status"], True)

        forged_context = Context()
        forged_context.local_provider = "/attacker"
        with self.assertRaises(PermissionError):
            coordinator.handle_collaboration(forged_context, wire)
        wrong_session = Context()
        wrong_session.session_id = "/another-request"
        with self.assertRaises(PermissionError):
            coordinator.handle_collaboration(wrong_session, wire)
        wrong_service = Context()
        wrong_service.assignment = SimpleNamespace(service="/wrong-service")
        with self.assertRaises(PermissionError):
            coordinator.handle_collaboration(wrong_service, wire)
        self.assertEqual(len(client.calls), 1)

        cancelled = []
        revoked_context = Context()
        revoked_context.budget = 500
        revoked_context._coordinator_work_budget_ms = lambda: revoked_context.budget
        revoked_client = _CoordinatorClient()
        start = revoked_client._request_as_coordinator

        def start_revoked(*args, **kwargs):
            request = start(*args, **kwargs)
            request.status = lambda: RequestState.EXECUTING
            request.cancel = cancelled.append
            return request

        def revoke_after_progress(status):
            revoked_context.statuses.append(status)
            revoked_context.budget = 0

        revoked_client._request_as_coordinator = start_revoked
        revoked_context.report_operation_status = revoke_after_progress
        InferenceCoordinator(revoked_client, value.coordinator_service).handle_collaboration(
            revoked_context, wire)
        self.assertEqual(cancelled, ["COORDINATOR_WORK_ENDED"])
        self.assertEqual(revoked_context.response, b"")
        self.assertLess(revoked_client.calls[0][1]["deadline"], datetime.now(timezone.utc) +
                        timedelta(milliseconds=550))

        registrations = []
        provider = SimpleNamespace(
            provider_identity=value.deployment_owner,
            add_collaboration_handler=lambda *args, **kwargs: registrations.append(
                (args, kwargs)))
        coordinator.register(provider)
        self.assertEqual(registrations[0][0][1], ["coordinator"])
        from ndnsf import decode_provider_capability_ack
        ack = decode_provider_capability_ack(
            registrations[0][1]["ack_handler"](b"request").payload).hint
        self.assertEqual(ack.service_payload["roles"], ["coordinator"])
        self.assertEqual(ack.provider_name, value.deployment_owner)


if __name__ == "__main__":
    unittest.main()
