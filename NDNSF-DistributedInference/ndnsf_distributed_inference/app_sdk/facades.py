"""Signed deployment materials and historical Provider configuration."""

from __future__ import annotations

import os

import json
from dataclasses import dataclass, field
import hashlib
import io
from pathlib import Path
from typing import Any, Callable, Mapping, Sequence

from ndnsf import (
    LargeDataReference,
    encode_large_data_reference_payload,
)

from ..client import ArtifactPublisher
from ..plan import (
    ArtifactSpec,
    DistributedInferencePlan,
    DependencyGraph,
    InferenceDependency,
    InferenceRole,
    RuntimeSpec,
)
from ..policy import DistributedInferenceDeployment, load_or_generate_deployment
from ..provider import (
    DistributedInferenceProvider,
    InferenceHandler,
    ProviderAdmissionPolicy,
    ProviderRuntimeContext,
)
from ..repo_reference import publication_manifest_name
from .contracts import DIRepoArtifactBinding


@dataclass(frozen=True)
class ModelPart:
    """One assignable model/runtime part in an application plan."""

    role: str
    model: bytes | str | Path
    artifact_name: str = ""
    filename: str = ""
    kind: str = "model"
    backend: str = ""
    cache_name: str = ""
    large_data_reference: dict = field(default_factory=dict)
    repo_manifest: dict = field(default_factory=dict)
    repo_binding: dict = field(default_factory=dict)
    runtime: RuntimeSpec | None = None
    service: str = ""
    metadata: dict = field(default_factory=dict)
    allow_dynamic_provisioning: bool = True
    provisioning_timeout_ms: int = 60000
    min_providers: int = 1
    max_providers: int = 1
    content_name: Mapping[str, str] = field(default_factory=dict)
    auxiliary_artifacts: dict[str, ArtifactSpec] = field(default_factory=dict)

    def payload(self) -> bytes:
        if isinstance(self.model, bytes):
            return self.model
        return Path(self.model).read_bytes()

    def inferred_filename(self) -> str:
        if self.filename:
            return self.filename
        if isinstance(self.model, (str, Path)):
            return Path(self.model).name
        return self.role.strip("/").replace("/", "-") + ".bin"


class InferencePlanBuilder:
    """Build a distributed inference plan using model/stage/shard language."""

    def __init__(self, *, service: str, model_name: str,
                 runtime: RuntimeSpec | None = None,
                 backend: str = "onnxruntime"):
        self.service = service
        self.model_name = model_name
        self.runtime = runtime or RuntimeSpec(
            name=f"/Runtime/{backend}",
            backend=backend,
            entrypoint="runner",
        )
        self._parts: list[ModelPart] = []
        self._dependencies: list[InferenceDependency] = []
        self._metadata: dict = {}

    @classmethod
    def for_service(
        cls,
        deployment: DistributedInferenceDeployment,
        service: str,
        *,
        runtime: RuntimeSpec | None = None,
        backend: str = "onnxruntime",
    ) -> "InferencePlanBuilder":
        service_policy = deployment.service_policy(service)
        builder = cls(
            service=service_policy.name,
            model_name=service_policy.model_name or service_policy.name,
            runtime=runtime,
            backend=backend,
        )
        builder._dependencies = list(service_policy.dependencies)
        return builder

    def metadata(self, **values) -> "InferencePlanBuilder":
        self._metadata.update(values)
        return self

    def add_part(
        self,
        *,
        role: str,
        model: bytes | str | Path,
        artifact_name: str = "",
        filename: str = "",
        kind: str = "model",
        backend: str = "",
        cache_name: str = "",
        large_data_reference: dict | None = None,
        repo_manifest: dict | None = None,
        repo_binding: dict | None = None,
        runtime: RuntimeSpec | None = None,
        service: str = "",
        metadata: dict | None = None,
        allow_dynamic_provisioning: bool = True,
        provisioning_timeout_ms: int = 60000,
        min_providers: int = 1,
        max_providers: int = 1,
        content_name: Mapping[str, str] | None = None,
        auxiliary_artifacts: Mapping[str, ArtifactSpec] | None = None,
    ) -> "InferencePlanBuilder":
        self._parts.append(ModelPart(
            role=role,
            model=model,
            artifact_name=artifact_name or self._default_artifact_name(role),
            filename=filename,
            kind=kind,
            backend=backend or self.runtime.backend,
            cache_name=cache_name,
            large_data_reference=dict(large_data_reference or {}),
            repo_manifest=dict(repo_manifest or {}),
            repo_binding=dict(repo_binding or {}),
            runtime=runtime or self.runtime,
            service=service,
            metadata=dict(metadata or {}),
            allow_dynamic_provisioning=allow_dynamic_provisioning,
            provisioning_timeout_ms=provisioning_timeout_ms,
            min_providers=min_providers,
            max_providers=max_providers,
            content_name=dict(content_name or {}),
            auxiliary_artifacts=dict(auxiliary_artifacts or {}),
        ))
        return self

    def add_grid_part(
        self,
        *,
        stage: int,
        shard: int,
        model: bytes | str | Path,
        artifact_name: str = "",
        filename: str = "",
        kind: str = "model",
        backend: str = "",
        runtime: RuntimeSpec | None = None,
        metadata: dict | None = None,
        content_name: Mapping[str, str] | None = None,
    ) -> "InferencePlanBuilder":
        """Add one role from a stage/shard split.

        The helper is only naming sugar. A model split can be horizontal,
        vertical, pipeline, tensor-parallel, or any application-defined layout
        as long as the APP gives each assignable unit a role name.
        """

        role = f"/Stage/{stage}/Shard/{shard}"
        return self.add_part(
            role=role,
            model=model,
            artifact_name=artifact_name,
            filename=filename,
            kind=kind,
            backend=backend,
            runtime=runtime,
            content_name=content_name,
            metadata={
                "stage": stage,
                "shard": shard,
                **dict(metadata or {}),
            },
        )

    def build(self) -> DistributedInferencePlan:
        if not self._parts:
            raise ValueError("distributed inference plan must contain at least one part")
        roles = []
        for part in self._parts:
            roles.append(InferenceRole(
                role=part.role,
                artifact_name=part.artifact_name,
                backend=part.backend,
                model_artifact=ArtifactSpec(
                    name="model",
                    payload=part.payload(),
                    filename=part.inferred_filename(),
                    kind=part.kind,
                    cache_name=part.cache_name,
                    large_data_reference=dict(part.large_data_reference or {}),
                    repo_manifest=dict(part.repo_manifest or {}),
                    content_name=dict(part.content_name),
                    repo_binding=dict(part.repo_binding or {}),
                ),
                runtime=part.runtime or self.runtime,
                service=part.service,
                allow_dynamic_provisioning=part.allow_dynamic_provisioning,
                provisioning_timeout_ms=part.provisioning_timeout_ms,
                min_providers=part.min_providers,
                max_providers=part.max_providers,
                metadata=dict(part.metadata),
                auxiliary_artifacts=dict(part.auxiliary_artifacts),
            ))
        return DistributedInferencePlan(
            service=self.service,
            model_name=self.model_name,
            roles=roles,
            dependencies=list(self._dependencies),
            metadata=dict(self._metadata),
        )

    def _default_artifact_name(self, role: str) -> str:
        model = self.model_name.strip("/") or "Model"
        if model.startswith("Model/"):
            model_prefix = "/" + model
        else:
            model_prefix = f"/Model/{model}"
        normalized_role = role.strip("/") or "Role"
        return f"{model_prefix}/{normalized_role}"


class DeploymentMaterials:
    """Describe codecs, material placement and publication for a deployment."""

    def __init__(self, deployment: DistributedInferenceDeployment,
                 client: ArtifactPublisher, *, optimization_suite=None):
        from .engine import DistributedInferenceEngine
        from ..planner.defaults import DefaultOptimizationSuite
        self.deployment = deployment
        self._client = client
        self.optimization_engine = DistributedInferenceEngine(
            optimization_suite or DefaultOptimizationSuite())
        self._input_encoders: dict[str, Callable[[Any], bytes]] = {}
        self._service_runtimes: dict[str, RuntimeSpec] = {}


    @classmethod
    def from_config(
        cls,
        config: str | Path,
        *,
        generated_policy_dir: str | Path = "/tmp/ndnsf-di-policy",
        group: str = "",
        permission_wait_ms: int = 2500,
        adaptive_admission: bool = False,
        optimization_suite=None,
    ) -> "DeploymentMaterials":
        trace_init = os.environ.get("NDNSF_DI_INIT_TRACE") == "1"
        if trace_init:
            print("NDNSF_DI_INIT_TRACE stage=load_or_generate_deployment_start",
                  flush=True)
        deployment = load_or_generate_deployment(config, generated_policy_dir)
        if trace_init:
            print("NDNSF_DI_INIT_TRACE stage=load_or_generate_deployment_done",
                  flush=True)
        client = ArtifactPublisher.connect(
            group=group or deployment.group,
            controller=deployment.controller,
            user=deployment.user,
            trust_schema=deployment.trust_schema,
            permission_wait_ms=permission_wait_ms,
            adaptive_admission=adaptive_admission,
        )
        if trace_init:
            print("NDNSF_DI_INIT_TRACE stage=client_connect_done", flush=True)
        return cls(
            deployment,
            client,
            optimization_suite=optimization_suite,
        )

    def service_plan(
        self,
        service: str,
        *,
        runtime: RuntimeSpec | None = None,
        artifact_references: dict | str | Path | None = None,
        local_artifacts: Mapping[str, ArtifactSpec] | None = None,
    ) -> DistributedInferencePlan:
        service_policy = self.deployment.service_policy(service)
        if not service_policy.artifacts:
            raise ValueError(
                f"service {service} has no artifact descriptions; "
                "use dynamic_provisioning=False for pre-deployed providers")
        manifests = self._load_artifact_references(artifact_references)
        runtime = runtime or self._service_runtimes.get(service) or self._default_runtime(service)
        builder = self.plan_builder(
            service,
            runtime=runtime,
            backend=runtime.backend or self._default_backend(service),
        )
        for artifact in service_policy.artifacts:
            role_manifests = self._artifact_references_for_role(manifests, artifact.role)
            role_runtime = runtime
            if role_manifests and runtime.artifact is not None and "runner" in role_manifests:
                runner_binding = self._repo_binding_for_entry(role_manifests["runner"])
                if runner_binding:
                    from ..repo_artifact_resolver import validate_binding_scope
                    runner_binding = validate_binding_scope(
                        runner_binding, role=artifact.role, artifact_slot="runner"
                    ).to_dict()
                runner_reference = (
                    {} if runner_binding else
                    self._large_data_reference_for_entry(role_manifests["runner"])
                )
                role_runtime = RuntimeSpec(
                    name=runtime.name,
                    backend=runtime.backend,
                    entrypoint=runtime.entrypoint,
                    artifact=ArtifactSpec(
                        name=runtime.artifact.name,
                        payload=b"",
                        filename=runtime.artifact.filename,
                        kind=runtime.artifact.kind,
                        executable=runtime.artifact.executable,
                        cache_name=runtime.artifact.cache_name,
                        large_data_reference=runner_reference,
                        repo_binding=runner_binding,
                    ),
                )
            model_binding = (
                self._repo_binding_for_entry(role_manifests["model"])
                if role_manifests and "model" in role_manifests else {}
            )
            if model_binding:
                from ..repo_artifact_resolver import validate_binding_scope
                model_binding = validate_binding_scope(
                    model_binding, role=artifact.role, artifact_slot="model"
                ).to_dict()
            model_reference = (
                {} if model_binding else
                self._large_data_reference_for_entry(role_manifests["model"])
                if role_manifests and "model" in role_manifests else {}
            )
            local = None
            if not model_binding:
                local = (local_artifacts or {}).get(artifact.role)
                if not isinstance(local, ArtifactSpec) or not local.content_name:
                    raise ValueError(f"local model role {artifact.role!r} requires an explicit ArtifactSpec context")
                if (local.kind != artifact.kind
                        or local.content_name.get("kind") not in {
                            "model-file", "artifact-file", "weights", "initializer", "tokenizer"}
                        or local.content_name.get("model_name") != builder.model_name):
                    raise ValueError(f"local model role {artifact.role!r} has incompatible model context")
            auxiliary_artifacts = {}
            for slot, entry in role_manifests.items():
                if slot in {"model", "runner"}:
                    continue
                binding = self._repo_binding_for_entry(entry)
                if binding:
                    from ..repo_artifact_resolver import validate_binding_scope
                    binding = validate_binding_scope(
                        binding, role=artifact.role, artifact_slot=slot
                    ).to_dict()
                large_reference = (
                    {} if binding else self._large_data_reference_for_entry(entry)
                )
                auxiliary_artifacts[slot] = ArtifactSpec(
                    name=slot,
                    payload=b"",
                    filename=str(entry.get("filename") or slot),
                    kind=str(entry.get("kind") or "artifact"),
                    cache_name=str(entry.get("cacheName") or entry.get("cache_name") or ""),
                    large_data_reference=large_reference,
                    repo_binding=binding,
                )
            builder.add_part(
                role=artifact.role,
                model=b"" if model_binding else local.payload,
                artifact_name=artifact.artifact_name,
                filename=artifact.filename,
                kind=artifact.kind,
                backend=artifact.backend or runtime.backend,
                cache_name=artifact.artifact_name,
                large_data_reference=model_reference,
                repo_binding=model_binding,
                content_name=local.content_name if local is not None else None,
                runtime=role_runtime,
                auxiliary_artifacts=auxiliary_artifacts,
                metadata=dict(artifact.metadata or {}),
                allow_dynamic_provisioning=True,
            )
        return builder.build()

    def register_runtime(self, service: str, runtime: RuntimeSpec) -> None:
        """Register a default runtime artifact for service-level invocation."""

        self.deployment.service_policy(service)
        self._service_runtimes[service] = runtime

    @staticmethod
    def _load_artifact_references(
        artifact_references: dict | str | Path | None,
    ) -> dict:
        if artifact_references is None:
            return {}
        if isinstance(artifact_references, dict):
            return dict(artifact_references)
        return json.loads(Path(artifact_references).read_text(encoding="utf-8"))

    @staticmethod
    def _artifact_references_for_role(manifests: dict, role: str) -> dict:
        if not manifests:
            return {}
        roles = manifests.get("roles", manifests)
        value = roles.get(role, {})
        if not isinstance(value, dict):
            raise ValueError(f"repo manifest entry for role {role} must be a mapping")
        return dict(value)

    @staticmethod
    def _large_data_reference_for_entry(entry: dict) -> dict:
        if not isinstance(entry, dict):
            raise ValueError("artifact reference entry must be a mapping")
        references = []
        for key in ("largeDataReference", "large_data_reference"):
            reference = entry.get(key)
            if not reference:
                continue
            if not isinstance(reference, dict):
                raise ValueError("largeDataReference must be a mapping")
            references.append(dict(reference))
        legacy_repo_source = {"repo", "repo-manifest", "repo_manifest"}
        if any(
            str(reference.get(source_key, "")).lower() in legacy_repo_source
            for reference in references
            for source_key in ("source", "sourceType")
        ):
            from ..repo_artifact_resolver import reject_legacy_repo_manifest
            reject_legacy_repo_manifest("DI largeDataReference repo-manifest")
        return references[0] if references else {}

    @staticmethod
    def _repo_binding_for_entry(entry: dict) -> dict:
        if not isinstance(entry, dict):
            raise ValueError("artifact reference entry must be a mapping")
        DeploymentMaterials._large_data_reference_for_entry(entry)
        legacy_repo_source = {"repo", "repo-manifest", "repo_manifest"}
        if (entry.get("repoManifest") or entry.get("repo_manifest")
                or any(str(entry.get(key, "")).lower() in legacy_repo_source
                       for key in ("source", "sourceType"))):
            from ..repo_artifact_resolver import reject_legacy_repo_manifest
            reject_legacy_repo_manifest("DI raw Repo manifest")
        has_camel_binding = "repoBinding" in entry
        has_snake_binding = "repo_binding" in entry
        if has_camel_binding and has_snake_binding:
            if entry["repoBinding"] != entry["repo_binding"]:
                raise ValueError("conflicting Repo binding aliases")
            raw = entry["repoBinding"]
        elif has_camel_binding:
            raw = entry["repoBinding"]
        elif has_snake_binding:
            raw = entry["repo_binding"]
        else:
            return {}
        if not raw:
            return {}
        return DIRepoArtifactBinding.from_dict(raw).to_dict()

    def _default_backend(self, service: str) -> str:
        service_policy = self.deployment.service_policy(service)
        for artifact in service_policy.artifacts:
            if artifact.backend:
                return artifact.backend
        return "onnxruntime"

    def _default_runtime(self, service: str) -> RuntimeSpec:
        backend = self._default_backend(service)
        return RuntimeSpec(
            name=f"/Runtime/{backend}",
            backend=backend,
            entrypoint="runner",
        )

    def describe_input(self, service: str) -> dict[str, Any]:
        """Describe the input payload expected by a service."""

        return dict(self.deployment.service_policy(service).input_schema or {})

    def describe_output(self, service: str) -> dict[str, Any]:
        """Describe the output payload returned by a service."""

        return dict(self.deployment.service_policy(service).output_schema or {})

    def register_input_encoder(
        self,
        service: str,
        encoder: Callable[[Any], bytes],
    ) -> None:
        """Register application logic that converts objects to request bytes."""

        self.deployment.service_policy(service)
        self._input_encoders[service] = encoder

    def encode_input(self, service: str, value: Any) -> bytes:
        """Encode one application input according to a service contract."""

        if isinstance(value, bytes):
            return value
        if isinstance(value, (bytearray, memoryview)):
            return bytes(value)
        contract = self.describe_input(service)
        encoder = self._input_encoders.get(service)
        if encoder is None:
            payload = self._encode_default_input(value, contract)
            if payload is None:
                raise ValueError(
                    f"service {service} has no registered input encoder and "
                    f"no built-in encoder matches contract={contract!r}")
        else:
            payload = encoder(value)
        if not isinstance(payload, bytes):
            raise TypeError("input encoder must return bytes")
        return payload

    @staticmethod
    def _encode_default_input(value: Any, contract: dict[str, Any]) -> bytes | None:
        codec = str(contract.get("codec", "")).lower()
        if codec != "npz":
            return None
        try:
            import numpy as np  # type: ignore
        except ImportError as exc:
            raise RuntimeError("built-in NPZ input encoding requires numpy") from exc

        fields = contract.get("fields", {})
        if isinstance(fields, Mapping):
            field_names = [str(name) for name in fields.keys()]
        else:
            field_names = []

        if isinstance(value, Mapping):
            values = {str(key): np.asarray(item) for key, item in value.items()}
        elif isinstance(value, tuple) and len(field_names) == len(value):
            values = {name: np.asarray(item) for name, item in zip(field_names, value)}
        elif isinstance(value, list) and len(field_names) == len(value):
            values = {name: np.asarray(item) for name, item in zip(field_names, value)}
        else:
            field_name = field_names[0] if len(field_names) == 1 else "input"
            values = {field_name: np.asarray(value)}

        buffer = io.BytesIO()
        np.savez(buffer, **values)
        return buffer.getvalue()

    def publish_large_payload(
        self,
        service: str,
        payload: bytes,
        *,
        object_label: str = "input",
        freshness_ms: int = 60000,
    ):
        """Publish a large application payload and return its NDNSF Data reference."""

        return self._client.user.publish_encrypted_large_data(
            service,
            bytes(payload),
            object_label=object_label,
            freshness_ms=freshness_ms,
            content_name={"kind": "input", "label": object_label,
                          "input_kind": "application"},
        )

    def publish_large_payload_reference(
        self,
        service: str,
        payload: bytes,
        *,
        object_label: str = "input",
        object_type: str = "",
        freshness_ms: int = 60000,
        digest: str = "",
    ) -> bytes:
        """Encode an encrypted large Data reference for signed deployment metadata."""

        published = self.publish_large_payload(
            service,
            payload,
            object_label=object_label,
            freshness_ms=freshness_ms,
        )
        if not published.success:
            raise RuntimeError(f"large payload publish failed: {published.error}")
        effective_digest = digest or ("sha256:" + hashlib.sha256(payload).hexdigest())
        return encode_large_data_reference_payload(LargeDataReference(
            data_name=publication_manifest_name(published),
            object_type=object_type,
            object_id=published.object_id,
            plaintext_size=len(payload),
            encrypted=True,
            digest=effective_digest,
        ))

    def shutdown(self) -> None:
        self._client.shutdown()

    def collaboration_status(self, request_id: str, *, timeout_ms: int = 500):
        """Return validated Provider-signed status snapshots for one request."""
        return self._client.user.collaboration_status(
            request_id, timeout_ms=timeout_ms)

    @property
    def service_user(self):
        """Expose the generic NDNSF collaboration owner for trusted composition."""
        return self._client.user

    def dependency_graph(self, service: str) -> DependencyGraph:
        return self.deployment.dependency_graph_for_service(service)

    def model_name_for_service(self, service: str) -> str:
        return self.deployment.service_policy(service).model_name

    def publish_service_manifest(
        self,
        service: str = "",
        *,
        object_label: str = "service-manifest",
        freshness_ms: int = 60000,
    ):
        """Publish the service manifest as signed NDN Data.

        The Python wrapper uses NDNSF encrypted large Data, which stores
        encrypted content in NDN Data packets signed by the local identity. The
        local ``.sha256`` file is only a fingerprint for deployment tooling; it
        is not a replacement for NDN Data signatures.
        """

        if not service:
            if len(self.deployment.services) != 1:
                raise ValueError(
                    "service must be specified when deployment has multiple services")
            service = self.deployment.services[0].name
        return self._client.user.publish_encrypted_large_data(
            service,
            self.deployment.service_manifest_payload(),
            object_label=object_label,
            freshness_ms=freshness_ms,
            content_name={"kind": "material", "label": object_label},
        )

    def plan_builder(self, service: str, *,
                     runtime: RuntimeSpec | None = None,
                     backend: str = "onnxruntime") -> InferencePlanBuilder:
        return InferencePlanBuilder.for_service(
            self.deployment,
            service,
            runtime=runtime,
            backend=backend,
        )


class APPDeployment:
    """Generate and inspect deployment files without starting NDNSF runtime."""

    def __init__(self, deployment: DistributedInferenceDeployment):
        self.deployment = deployment

    @classmethod
    def from_config(
        cls,
        config: str | Path,
        *,
        generated_policy_dir: str | Path = "/tmp/ndnsf-di-policy",
    ) -> "APPDeployment":
        return cls(load_or_generate_deployment(config, generated_policy_dir))

    @property
    def trust_schema(self) -> str:
        return self.deployment.trust_schema

    @property
    def policy_file(self) -> str:
        return self.deployment.policy_file

    def roles_for_service(self, service: str) -> list[str]:
        return list(self.deployment.service_policy(service).roles)

    def dependency_graph(self, service: str) -> DependencyGraph:
        return self.deployment.dependency_graph_for_service(service)

    def model_name_for_service(self, service: str) -> str:
        return self.deployment.service_policy(service).model_name


class APPProvider:
    """Network-serving facade used by the public ``app_sdk.APPProvider``.

    ``from_config`` creates one Python-bound Core ServiceProvider. The public
    facade in ``app_sdk.provider`` delegates to this instance; it does not
    launch a native-provider executable or a second network Provider. Keep this
    import path for existing callers; new application code uses ``app_sdk``.
    """

    def __init__(self, deployment: DistributedInferenceDeployment,
                 provider: DistributedInferenceProvider):
        self.deployment = deployment
        self._provider = provider

    @property
    def provider_boot_epoch(self) -> str:
        """Return the boot epoch authenticated by NDNSF Core."""

        return self._provider.provider_boot_epoch

    @classmethod
    def from_config(
        cls,
        config: str | Path,
        *,
        generated_policy_dir: str | Path = "/tmp/ndnsf-di-policy",
        provider_id: str = "",
        group: str = "",
        handler_threads: int = 4,
        ack_threads: int = 2,
        handler_workers: int = 0,
        bootstrap_token: str = "",
        grant_authority_public_key=None,
        grant_authority_identity: str = "",
        grant_recipient_private_key=None,
    ) -> "APPProvider":
        deployment = load_or_generate_deployment(config, generated_policy_dir)
        provider = DistributedInferenceProvider.create(
            provider_id=provider_id,
            group=group or deployment.group,
            controller=deployment.controller,
            provider_prefix=deployment.provider_prefix,
            trust_schema=deployment.trust_schema,
            handler_threads=handler_threads,
            ack_threads=ack_threads,
            handler_workers=handler_workers,
            bootstrap_token=bootstrap_token,
            grant_authority_public_key=grant_authority_public_key,
            grant_authority_identity=grant_authority_identity,
            grant_recipient_private_key=grant_recipient_private_key,
        )
        return cls(deployment, provider)

    def serve_service(
        self,
        *,
        service: str,
        roles: Sequence[str] | str,
        handler: InferenceHandler,
        backends: Sequence[str] = (),
        temp_dir: str | None = None,
        queue_depth: int = 0,
        has_model: bool = False,
        can_provision: bool = True,
        allow_executables: bool = False,
        readiness_probe: Callable[[], Any] | None = None,
        local_artifacts: dict[str, dict] | None = None,
        admission_policy: ProviderAdmissionPolicy | None = None,
        ready_without_model: bool = False,
        selection_offer_issuer=None,
        selection_offer_issuer_v3=None,
        selection_participant=None,
        selection_wal_path: str | None = None,
        selection_storage_key: bytes | None = None,
        selection_storage_key_epoch: str = "",
        selection_max_prepare_ms: int = 1000,
        selection_cached_shards=None,
        selection_reusable_state=None,
        runtime_preparer=None,
        repo_resolver=None,
    ) -> None:
        if allow_executables:
            self.deployment.require_executable_artifacts_allowed()
        if isinstance(roles, str):
            if roles.lower() == "all":
                roles = self.roles_for_service(service)
            else:
                roles = [part.strip() for part in roles.split(",") if part.strip()]
        service_policy = self.deployment.service_policy(service)
        policy_artifacts = {
            artifact.role: {
                "path": artifact.path,
                "artifact": artifact.artifact_name,
                "filename": artifact.filename,
                "kind": artifact.kind,
                "backend": artifact.backend,
                "metadata": dict(artifact.metadata or {}),
            }
            for artifact in service_policy.artifacts
        }
        if local_artifacts is not None:
            for role, artifact in policy_artifacts.items():
                local_artifacts.setdefault(role, artifact)
            policy_artifacts = local_artifacts
        self._provider.add_capability_handler(
            service,
            list(roles),
            handler,
            backends=backends,
            temp_dir=temp_dir,
            queue_depth=queue_depth,
            has_model=has_model,
            can_provision=can_provision,
            allow_executables=allow_executables,
            dependency_graph=self.deployment.dependency_graph_for_service(service),
            local_artifacts=policy_artifacts,
            readiness_probe=readiness_probe,
            admission_policy=admission_policy,
            ready_without_model=ready_without_model,
            selection_offer_issuer=selection_offer_issuer,
            selection_offer_issuer_v3=selection_offer_issuer_v3,
            selection_participant=selection_participant,
            selection_wal_path=selection_wal_path,
            selection_storage_key=selection_storage_key,
            selection_storage_key_epoch=selection_storage_key_epoch,
            selection_max_prepare_ms=selection_max_prepare_ms,
            selection_cached_shards=selection_cached_shards,
            selection_reusable_state=selection_reusable_state,
            runtime_preparer=runtime_preparer,
            repo_resolver=repo_resolver,
            register_simple_service=(
                repo_resolver is None
                and selection_offer_issuer is None
                and selection_offer_issuer_v3 is None
                and len(list(roles)) == 1
                and not list(self.deployment.service_policy(service).dependencies)
            ),
        )

    def serve(
        self,
        *,
        service: str,
        roles: Sequence[str] | str,
        handler: InferenceHandler,
        backends: Sequence[str] = (),
        temp_dir: str | None = None,
        queue_depth: int = 0,
        has_model: bool = False,
        can_provision: bool = True,
        allow_executables: bool = False,
        readiness_probe: Callable[[], Any] | None = None,
        local_artifacts: dict[str, dict] | None = None,
        admission_policy: ProviderAdmissionPolicy | None = None,
        ready_without_model: bool = False,
        repo_resolver=None,
    ) -> None:
        self.serve_service(
            service=service,
            roles=roles,
            handler=handler,
            backends=backends,
            temp_dir=temp_dir,
            queue_depth=queue_depth,
            has_model=has_model,
            can_provision=can_provision,
            allow_executables=allow_executables,
            readiness_probe=readiness_probe,
            local_artifacts=local_artifacts,
            repo_resolver=repo_resolver,
            admission_policy=admission_policy,
            ready_without_model=ready_without_model,
        )

    def roles_for_service(self, service: str) -> list[str]:
        return list(self.deployment.service_policy(service).roles)

    def dependency_graph(self, service: str) -> DependencyGraph:
        return self.deployment.dependency_graph_for_service(service)

    def model_name_for_service(self, service: str) -> str:
        return self.deployment.service_policy(service).model_name

    def run(self) -> int:
        return self._provider.run()

    def start(self) -> None:
        """Start Core after all service registrations are installed."""
        self._provider.start()

    def stop(self) -> int:
        return self._provider.stop()

    def _stream_fault_test_access(self):
        return self._provider.provider._stream_fault_test_access()
