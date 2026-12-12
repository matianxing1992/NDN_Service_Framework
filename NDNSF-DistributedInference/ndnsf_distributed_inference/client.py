"""Service transport and material publication for signed deployments."""

from __future__ import annotations

import hashlib
import json
import secrets
from dataclasses import dataclass
from threading import Lock

from ndnsf import ServiceUser

from .artifact_deployment import publish_execution_artifact_spec
from .repo_reference import publication_manifest_name
from .plan import DistributedInferencePlan


@dataclass(frozen=True)
class InferenceResult:
    status: bool
    payload: bytes = b""
    error: str = ""
    request_id: str = ""
    data_name: str = ""
    signer_certificate: str = ""
    wire_digest: str = ""


@dataclass(frozen=True)
class PublishedPlanReferences:
    artifact_data_names: dict[str, str]
    scope_key_data_names: dict[str, str]


def _plan_fingerprint(plan: DistributedInferencePlan) -> str:
    payload = {
        "service": plan.service,
        "model": plan.model_name,
        "roles": [
            {
                "role": role.role,
                "artifact": role.artifact_name,
                "backend": role.backend,
                "service": role.service,
                "allowDynamicProvisioning": role.allow_dynamic_provisioning,
                "modelArtifact": _artifact_fingerprint(role.model_artifact),
                "runtime": {
                    "name": role.runtime.name,
                    "backend": role.runtime.backend,
                    "entrypoint": role.runtime.entrypoint,
                    "artifact": (
                        _artifact_fingerprint(role.runtime.artifact)
                        if role.runtime.artifact is not None else None
                    ),
                },
                "auxiliaryArtifacts": {
                    name: _artifact_fingerprint(artifact)
                    for name, artifact in sorted(role.auxiliary_artifacts.items())
                },
                "metadata": _jsonable(role.metadata),
            }
            for role in plan.roles
        ],
        "dependencies": [
            {
                "producers": list(dep.producers),
                "consumers": list(dep.consumers),
                "keyScope": dep.key_scope,
                "topicPrefix": dep.topic_prefix,
                "required": dep.required,
                "tensors": list(dep.tensors),
                "objectNameTemplate": dep.object_name_template,
                "expectedSegments": dep.expected_segments,
                "expectedBytes": dep.expected_bytes,
            }
            for dep in plan.dependencies
        ],
        "metadata": _jsonable(plan.metadata),
        "contentionRetry": {
            "maxAttempts": plan.contention_retry.max_attempts,
            "totalDeadlineMs": plan.contention_retry.total_deadline_ms,
            "baseBackoffMs": plan.contention_retry.base_backoff_ms,
            "maxBackoffMs": plan.contention_retry.max_backoff_ms,
        },
    }
    encoded = json.dumps(
        payload,
        sort_keys=True,
        separators=(",", ":"),
    ).encode("utf-8")
    return hashlib.sha256(encoded).hexdigest()


def _artifact_fingerprint(artifact) -> dict:
    payload = bytes(artifact.payload or b"")
    return {
        "name": artifact.name,
        "filename": artifact.filename,
        "kind": artifact.kind,
        "executable": artifact.executable,
        "cacheName": artifact.cache_name,
        "payloadSha256": hashlib.sha256(payload).hexdigest() if payload else "",
        "payloadSize": len(payload),
        "largeDataReference": _jsonable(artifact.large_data_reference),
        "repoManifest": _jsonable(artifact.repo_manifest),
        "contentName": dict(artifact.content_name),
        "repoBinding": _jsonable(artifact.repo_binding),
    }


def _jsonable(value):
    try:
        json.dumps(value, sort_keys=True)
        return value
    except TypeError:
        if isinstance(value, dict):
            return {str(key): _jsonable(item) for key, item in value.items()}
        if isinstance(value, (list, tuple)):
            return [_jsonable(item) for item in value]
        return repr(value)


class ArtifactPublisher:
    """Publish deployment artifacts and keys without invoking inference."""

    def __init__(self, user: ServiceUser):
        self.user = user
        self.user.start()
        self._published_plan_lock = Lock()
        self._published_plans: dict[str, PublishedPlanReferences] = {}

    @classmethod
    def connect(
        cls,
        *,
        group: str,
        controller: str,
        user: str,
        trust_schema: str,
        permission_wait_ms: int = 2500,
        handler_threads: int = 2,
        ack_threads: int = 2,
        adaptive_admission: bool = False,
        serve_certificates: bool = True,
    ) -> "ArtifactPublisher":
        return cls(ServiceUser(
            group=group,
            controller=controller,
            user=user,
            trust_schema=trust_schema,
            permission_wait_ms=permission_wait_ms,
            handler_threads=handler_threads,
            ack_threads=ack_threads,
            adaptive_admission=adaptive_admission,
            serve_certificates=serve_certificates,
        ))

    def publish_plan_artifacts(
        self,
        plan: DistributedInferencePlan,
        *,
        object_label_prefix: str = "inference",
        freshness_ms: int = 60000,
    ) -> dict[str, str]:
        artifact_data_names: dict[str, str] = {}
        for role in plan.roles:
            published = publish_execution_artifact_spec(
                self.user,
                plan.service,
                role=role.role,
                backend=role.backend,
                entrypoint=role.runtime.entrypoint,
                artifacts=role.artifacts(),
                expected_model_name=plan.model_name,
                metadata={
                    "model": plan.model_name,
                    "role": role.role,
                    "runtime": role.runtime.name,
                    **dict(plan.metadata),
                    **dict(role.metadata),
                },
                object_label_prefix=object_label_prefix,
                freshness_ms=freshness_ms,
            )
            if not published.success:
                raise RuntimeError(
                    f"artifact publish failed for {role.role}: {published.error}")
            artifact_data_names[role.role] = publication_manifest_name(published)
        return artifact_data_names

    def publish_scope_keys(
        self,
        plan: DistributedInferencePlan,
        *,
        object_label_prefix: str = "inference-scope-key",
        freshness_ms: int = 60000,
    ) -> dict[str, str]:
        scope_key_data_names: dict[str, str] = {}
        for scope in plan.key_scopes():
            result = self.user.publish_encrypted_large_data(
                plan.service,
                secrets.token_bytes(32),
                object_label=f"{object_label_prefix}-{scope}",
                freshness_ms=freshness_ms,
            )
            if not result.success:
                raise RuntimeError(f"scope key publish failed for {scope}: {result.error}")
            scope_key_data_names[scope] = publication_manifest_name(result)
        return scope_key_data_names

    def publish_scope_keys_for_scopes(
        self,
        service: str,
        key_scopes: dict[str, list[str]],
        *,
        object_label_prefix: str = "inference-scope-key",
        freshness_ms: int = 60000,
    ) -> dict[str, str]:
        scope_key_data_names: dict[str, str] = {}
        for scope in key_scopes:
            result = self.user.publish_encrypted_large_data(
                service,
                secrets.token_bytes(32),
                object_label=f"{object_label_prefix}-{scope}",
                freshness_ms=freshness_ms,
            )
            if not result.success:
                raise RuntimeError(f"scope key publish failed for {scope}: {result.error}")
            scope_key_data_names[scope] = publication_manifest_name(result)
        return scope_key_data_names

    def _published_plan_references(
        self,
        plan: DistributedInferencePlan,
        *,
        freshness_ms: int,
    ) -> PublishedPlanReferences:
        fingerprint = _plan_fingerprint(plan)
        with self._published_plan_lock:
            cached = self._published_plans.get(fingerprint)
            if cached is not None:
                print(
                    "NDNSF_DI_PLAN_CACHE "
                    f"service={plan.service} fingerprint={fingerprint[:16]} hit=true",
                    flush=True,
                )
                return cached
            artifact_data_names = self.publish_plan_artifacts(
                plan,
                object_label_prefix="inference-artifact",
                freshness_ms=freshness_ms,
            )
            scope_key_data_names = self.publish_scope_keys(
                plan,
                object_label_prefix="inference-scope-key",
                freshness_ms=freshness_ms,
            )
            published = PublishedPlanReferences(
                artifact_data_names=artifact_data_names,
                scope_key_data_names=scope_key_data_names,
            )
            self._published_plans[fingerprint] = published
            print(
                "NDNSF_DI_PLAN_CACHE "
                f"service={plan.service} fingerprint={fingerprint[:16]} hit=false "
                f"artifacts={len(artifact_data_names)} scopes={len(scope_key_data_names)}",
                flush=True,
            )
            return published

    def shutdown(self) -> None:
        self.user.stop()
