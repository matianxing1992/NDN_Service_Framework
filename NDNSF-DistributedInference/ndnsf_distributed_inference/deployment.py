"""Fail-closed distributed execution lease transactions for NDNSF-DI."""

from __future__ import annotations

import base64
from dataclasses import dataclass, field, replace
from enum import Enum
import json
import logging
from threading import Event, Thread
import time
from typing import Any, Callable, Iterable, Mapping, Protocol

from ndnsf import (
    AckCandidate,
    AckDecision,
    ExecutionLeaseBinding,
    GenericExecutionLease,
    ProviderCapabilityHint,
    ProviderExecutionLeaseTable,
    ServiceDiscoveryRecord,
    ServiceOperationState,
    ServiceOperationStatus,
    decode_provider_capability_ack,
    parse_ack_metadata,
    to_plain,
)

from .core.runtime_contracts import (
    MeasuredTelemetrySnapshotV1,
    PlanFeasibilityDecisionV1,
    PlanFeasibilityRequirementsV1,
    evaluate_plan_feasibility,
)
from .core.deployment_control import (
    AtomicReservationBook, ReservationDecisionAuthority, SelectionDecision,
)
from .core.conflict_coordination import ConflictAdmissionCoordinator
from .core.recovery import (
    BoundedRecoveryController,
    RecoveryAction,
    RecoveryAttempt,
    RecoveryReason,
)

_LOG = logging.getLogger("ndnsf.di.recovery")


LEASE_SERVICE_NAME = "/Inference/Control/Lease"
LEASE_CODEC_SCHEMA = "ndnsf-di-execution-lease-operation-v1"
RESERVATION_JOURNAL_KIND = "spec129-reservation-book-v1"
CONFLICT_COORDINATOR_JOURNAL_KIND = "spec130-conflict-coordinator-v1"


def bind_reservation_handlers(
    provider, service: str, *,
    reservation_book: AtomicReservationBook | None = None,
    reservation_authorizer: Callable[[Mapping[str, object]], bool] | None = None,
    conflict_admission_gate: Callable[[Mapping[str, object]], Mapping[str, object] | bool] | None = None,
    require_conflict_admission: bool = False,
    reservation_resource_id: str = "",
    reservation_resource_sequence: int = 0,
    reservation_units: int = 1,
    reservation_lease_ms: int = 5000,
    reservation_signature: str = "provider-reservation-signature",
) -> Callable[[Mapping[str, object], AckDecision], AckDecision]:
    """Bind R1 decisions and terminal release to the book used for authorized ACKs."""
    def attach_negotiated_reservation(
        context: Mapping[str, object], decision: AckDecision,
    ) -> AckDecision:
        capabilities = dict(context.get("request_capabilities", {}) or {})
        if capabilities.get("DIReservationSelectionV1") != "required":
            return decision
        if not decision.status:
            return decision
        if reservation_book is None or reservation_authorizer is None:
            return AckDecision(status=False, message="DI_RESERVATION_UNAVAILABLE")
        intent = dict(context.get("deployment_intent", {}) or {})
        conflict_fields: dict[str, object] = {}
        conflict_required = capabilities.get("DIConflictAdmissionV1") == "required"
        if require_conflict_admission and not conflict_required:
            return AckDecision(
                status=False, message="DI_CONFLICT_ADMISSION_REQUIRED")
        if conflict_required:
            if conflict_admission_gate is None:
                return AckDecision(
                    status=False, message="DI_CONFLICT_ADMISSION_UNAVAILABLE")
            try:
                gate_result = conflict_admission_gate(context)
                if isinstance(gate_result, Mapping):
                    conflict_fields = dict(gate_result)
                    admitted = bool(conflict_fields.get("admitted", True))
                else:
                    admitted = bool(gate_result)
                if not admitted:
                    return AckDecision(
                        status=False, message="DI_CONFLICT_ADMISSION_REJECTED")
                canonical_resource_id = str(
                    conflict_fields.get("canonicalResourceId", ""))
                resource_sequence = int(
                    conflict_fields.get("resourceSequence", 0))
                if not canonical_resource_id or resource_sequence <= 0:
                    return AckDecision(
                        status=False, message="DI_CONFLICT_ADMISSION_INVALID")
                if (reservation_resource_id and
                        canonical_resource_id != reservation_resource_id):
                    return AckDecision(
                        status=False, message="DI_CONFLICT_RESOURCE_MISMATCH")
            except Exception as exc:  # fail closed before local reserve
                return AckDecision(
                    status=False,
                    message=f"DI_CONFLICT_ADMISSION_REJECTED:{exc}")
        else:
            canonical_resource_id = str(reservation_resource_id)
            resource_sequence = int(reservation_resource_sequence)
        try:
            lease = reservation_book.reserve(
                requester=str(intent["requesterIdentity"]), service=service,
                request_id=str(intent["requestId"]),
                attempt=int(intent.get("attempt", "1")),
                units=int(reservation_units), now_ms=int(time.time() * 1000),
                requested_lease_ms=int(reservation_lease_ms),
                authorized=bool(reservation_authorizer(context)),
                signature=reservation_signature,
                canonical_resource_id=canonical_resource_id,
                resource_sequence=resource_sequence)
        except PermissionError:
            return AckDecision(status=False, message="DI_RESERVATION_UNAUTHORIZED")
        except (KeyError, TypeError, ValueError, RuntimeError) as exc:
            return AckDecision(status=False, message=f"DI_RESERVATION_REJECTED:{exc}")
        lease_fields = dict(lease.fields)
        if conflict_fields:
            for target, source in (
                    ("conflictPermitId", "permitId"),
                    ("conflictAuthorityEpoch", "authorityEpoch"),
                    ("conflictAuthorityDigest", "authorityDigest")):
                value = str(conflict_fields.get(source, ""))
                if value:
                    lease_fields[target] = value
        return replace(decision, reservation_lease=lease_fields)

    if reservation_book is not None:
        decision_authority = ReservationDecisionAuthority(reservation_book)

        def apply_decision(fields: Mapping[str, str]) -> Mapping[str, str]:
            receipt = decision_authority.apply(
                SelectionDecision(dict(fields)), now_ms=int(time.time() * 1000))
            return receipt.fields

        provider.set_r1_selection_decision_handler(
            service, apply_decision)
        provider.set_r1_reservation_terminal_handler(
            service,
            lambda reservation_id, cause: reservation_book.release(
                reservation_id, reason=str(cause),
                now_ms=int(time.time() * 1000)))

    return attach_negotiated_reservation


class JournaledReservationBook:
    """Crash-recoverable adapter for the provider-local R1 reservation book."""

    def __init__(self, book: AtomicReservationBook, journal, *, now_ms: int) -> None:
        if journal is None:
            raise ValueError("reservation book requires a durable journal")
        self.book = book
        self.journal = journal
        matching = [record for record in journal.records()
                    if record.get("kind") == RESERVATION_JOURNAL_KIND]
        if matching:
            snapshot = dict(matching[-1]["payload"])
            if (snapshot.get("provider") == self.book.provider and
                    snapshot.get("boot_epoch") != self.book.boot_epoch):
                reclaimed = sum(
                    1 for item in snapshot.get("items", ())
                    if item.get("state") in {"TENTATIVE", "COMMITTED"})
                if reclaimed:
                    self.book.release_counters["PROVIDER_RESTART"] = reclaimed
            else:
                self.book.restore(snapshot, now_ms=now_ms)
        self._persist("RESTORE")

    def _persist(self, cause: str) -> None:
        payload = self.book.snapshot()
        payload["journal_cause"] = str(cause)
        self.journal.append(RESERVATION_JOURNAL_KIND, payload)

    def reserve(self, **kwargs):
        try:
            lease = self.book.reserve(**kwargs)
        except Exception:
            self._persist("RESERVE_REJECTED")
            raise
        self._persist("RESERVED")
        return lease

    def commit(self, reservation_id: str, *, now_ms: int):
        item = self.book.commit(reservation_id, now_ms=now_ms)
        self._persist("COMMITTED")
        return item

    def release(self, reservation_id: str, *, reason: str,
                now_ms: int = 0) -> bool:
        changed = self.book.release(reservation_id, reason=reason, now_ms=now_ms)
        self._persist(reason)
        return changed

    def expire(self, *, now_ms: int) -> int:
        count = self.book.expire(now_ms=now_ms)
        if count:
            self._persist("LEASE_EXPIRED")
        return count

    def shutdown(self) -> int:
        count = self.book.shutdown()
        self._persist("PROVIDER_SHUTDOWN")
        return count

    def live_units(self, *, now_ms: int) -> int:
        return self.book.live_units(now_ms=now_ms)

    def reservation_binding(self, reservation_id: str, *, now_ms: int):
        return self.book.reservation_binding(reservation_id, now_ms=now_ms)

    @property
    def release_counters(self):
        return self.book.release_counters

    def __getattr__(self, name):
        return getattr(self.book, name)


class JournaledConflictAdmissionCoordinator:
    """Persist every Spec 130 coordinator mutation as a complete snapshot."""

    def __init__(self, coordinator: ConflictAdmissionCoordinator, journal) -> None:
        if journal is None:
            raise ValueError("conflict coordinator requires a durable journal")
        self.journal = journal
        matching = [record for record in journal.records()
                    if record.get("kind") == CONFLICT_COORDINATOR_JOURNAL_KIND]
        self.coordinator = coordinator
        if matching:
            restored = ConflictAdmissionCoordinator.restore(
                dict(matching[-1]["payload"]))
            if restored.authority.scope != coordinator.authority.scope:
                raise ValueError("coordinator journal scope mismatch")
            if restored.authority.epoch > coordinator.authority.epoch:
                raise RuntimeError("configured authority epoch is stale")
            if restored.authority.epoch == coordinator.authority.epoch:
                if restored.authority != coordinator.authority:
                    raise RuntimeError("competing authority at recovered epoch")
                self.coordinator = restored
            else:
                if any(item.state in {"GRANTED", "ACTIVE"}
                       for item in restored.permits):
                    raise RuntimeError("cannot replace authority while recovered permits are live")
                restored.rotate_authority(coordinator.authority, now=0)
                self.coordinator = restored
        self._persist("RESTORE")

    def _persist(self, cause: str) -> None:
        payload = self.coordinator.snapshot()
        payload["journal_cause"] = str(cause)
        self.journal.append(CONFLICT_COORDINATOR_JOURNAL_KIND, payload)

    def register_declarations(self, *args, **kwargs):
        value = self.coordinator.register_declarations(*args, **kwargs)
        self._persist("DECLARATIONS")
        return value

    def submit(self, *args, **kwargs):
        value = self.coordinator.submit(*args, **kwargs)
        self._persist("SUBMIT")
        return value

    def grant_next(self, *args, **kwargs):
        value = self.coordinator.grant_next(*args, **kwargs)
        self._persist("GRANT")
        return value

    def activate(self, *args, **kwargs):
        value = self.coordinator.activate(*args, **kwargs)
        self._persist("ACTIVATE")
        return value

    def release(self, *args, **kwargs):
        value = self.coordinator.release(*args, **kwargs)
        self._persist("RELEASE")
        return value

    def expire(self, *args, **kwargs):
        value = self.coordinator.expire(*args, **kwargs)
        self._persist("EXPIRE")
        return value

    def set_available(self, *args, **kwargs):
        value = self.coordinator.set_available(*args, **kwargs)
        self._persist("AUTHORITY_MODE")
        return value

    def snapshot(self):
        return self.coordinator.snapshot()

    def __getattr__(self, name):
        return getattr(self.coordinator, name)


class ProviderTelemetryRegistry:
    """Retain only monotonic measured telemetry for each provider boot."""

    def __init__(self) -> None:
        self._current: dict[str, MeasuredTelemetrySnapshotV1] = {}
        self._retired_boots: dict[str, set[str]] = {}

    def retain_from_service_payload(
        self,
        payload: dict[str, Any],
        *,
        expected_provider_name: str = "",
        expected_provider_boot_id: str = "",
    ) -> MeasuredTelemetrySnapshotV1:
        snapshot = MeasuredTelemetrySnapshotV1.from_service_payload(payload)
        if expected_provider_name and snapshot.provider_name != expected_provider_name:
            raise ValueError("telemetry does not match expected provider name")
        if expected_provider_boot_id and snapshot.provider_boot_id != expected_provider_boot_id:
            raise ValueError("telemetry does not match expected provider boot")
        self.retain(snapshot)
        return snapshot

    def retain(self, snapshot: MeasuredTelemetrySnapshotV1) -> None:
        if not snapshot.provider_name or not snapshot.provider_boot_id:
            raise ValueError("telemetry provider identity is incomplete")
        retired = self._retired_boots.setdefault(snapshot.provider_name, set())
        if snapshot.provider_boot_id in retired:
            raise ValueError("telemetry arrived from a retired provider boot")
        current = self._current.get(snapshot.provider_name)
        if current is not None and current.provider_boot_id == snapshot.provider_boot_id:
            if snapshot.sequence <= current.sequence:
                raise ValueError("telemetry sequence did not advance")
            if snapshot.resource_sequence <= current.resource_sequence:
                raise ValueError("resource telemetry sequence did not advance")
            if snapshot.evidence_epoch < current.evidence_epoch:
                raise ValueError("execution evidence epoch regressed")
            current_identity = (
                current.runner_kind, current.runtime_version, current.model_digest,
                current.plan_digest, tuple(sorted(current.artifact_digests.items())),
            )
            next_identity = (
                snapshot.runner_kind, snapshot.runtime_version, snapshot.model_digest,
                snapshot.plan_digest, tuple(sorted(snapshot.artifact_digests.items())),
            )
            if current_identity != next_identity:
                raise ValueError("runtime or artifact identity changed within provider boot")
        elif current is not None:
            retired.add(current.provider_boot_id)
        self._current[snapshot.provider_name] = snapshot

    def get(self, provider_name: str) -> MeasuredTelemetrySnapshotV1 | None:
        return self._current.get(provider_name)


def deployment_roles_from_ack_candidate(candidate: AckCandidate) -> list[str]:
    """Return DI roles represented by a ready or provisioning ACK."""
    decoded = decode_provider_capability_ack(
        bytes(candidate.payload),
        provider_name=str(candidate.provider_name),
        service_name=str(candidate.service_name),
    )
    hint = decoded.hint
    fields = dict(hint.service_payload)

    def roles_from(value: Any) -> list[str]:
        if value is None:
            return []
        if isinstance(value, str):
            return [item.strip() for item in value.split(",") if item.strip()]
        if isinstance(value, (list, tuple)):
            return [str(item).strip() for item in value if str(item).strip()]
        return [str(value).strip()] if str(value).strip() else []

    if candidate.status:
        record = ServiceDiscoveryRecord.from_provider_capability_hint(hint)
        if not record.ready_for_new_request():
            return []
        return roles_from(fields.get("roles"))
    reason = str(hint.reason_code or fields.get(
        "negativeAckReason", candidate.message)).strip()
    if reason.replace("_", "").replace("-", "").upper() != "MODELUNAVAILABLE":
        return []
    roles = roles_from(fields.get("provisioningRole"))
    roles.extend(role for role in roles_from(fields.get("roles")) if role not in roles)
    return roles


_DEPLOYMENT_STATUS_PRIORITY = {
    "ACTIVE": 0, "IDLE": 1, "DEGRADED": 2, "DISK_RESIDENT": 3,
    "PROVISIONING": 4, "EVICTED": 5, "REJECTED": 6, "NOT_FOUND": 7,
}


def deployment_operation_status(
    deployment: dict[str, Any], *, operation: str = "DEPLOYMENT"
) -> dict[str, Any]:
    existing = deployment.get("operationStatus", deployment.get("operation_status"))
    if isinstance(existing, dict):
        try:
            return to_plain(ServiceOperationStatus.from_dict(existing))
        except Exception:
            pass
    status = str(deployment.get("status", "")).upper()
    state = {
        "PROVISIONING": ServiceOperationState.RUNNING,
        "REJECTED": ServiceOperationState.FAILED,
        "NOT_FOUND": ServiceOperationState.FAILED,
        "EVICTED": ServiceOperationState.CANCELED,
        "DEGRADED": ServiceOperationState.WAITING_INPUT,
    }.get(status, ServiceOperationState.DONE)
    progress = {
        "PROVISIONING": 0.5, "REJECTED": 0.0, "NOT_FOUND": 0.0,
        "DEGRADED": 0.75,
    }.get(status, 1.0)
    deployment_id = str(deployment.get("deploymentId", deployment.get("deployment_id", "")))
    result = ServiceOperationStatus(
        operation_id=deployment_id or operation.lower(),
        operation=operation,
        service_name=str(deployment.get("serviceName", deployment.get("service_name", ""))),
        state=state,
        reason_code=status if status in {"REJECTED", "NOT_FOUND"} else "",
        message=str(deployment.get("reason", "")) or status.lower(),
        progress=progress,
        updated_at_ms=int(deployment.get("updatedAtMs", deployment.get("updated_at_ms", 0)) or 0),
        metadata={
            "deploymentStatus": status,
            "planId": deployment.get("planId", deployment.get("plan_id", "")),
            "refCount": deployment.get("refCount", deployment.get("ref_count", 0)),
        },
    )
    return to_plain(result)


def with_deployment_operation_status(
    deployment: dict[str, Any], *, operation: str = "DEPLOYMENT"
) -> dict[str, Any]:
    result = dict(deployment)
    result["operationStatus"] = deployment_operation_status(result, operation=operation)
    return result


def deployment_sort_key(deployment: dict[str, Any]) -> tuple[int, str]:
    status = ""
    payload = deployment.get("operationStatus", deployment.get("operation_status"))
    if isinstance(payload, dict):
        try:
            operation_status = ServiceOperationStatus.from_dict(payload)
            status = str(operation_status.metadata.get("deploymentStatus", "")).upper()
            if not status:
                priority = {
                    ServiceOperationState.DONE: 0,
                    ServiceOperationState.WAITING_INPUT: 2,
                    ServiceOperationState.RUNNING: 4,
                    ServiceOperationState.CANCELED: 5,
                    ServiceOperationState.FAILED: 6,
                    ServiceOperationState.EXPIRED: 6,
                }
                return (priority.get(operation_status.state, 99),
                        str(deployment.get("deploymentId", "")))
        except Exception:
            status = ""
    if not status:
        status = str(deployment.get("status", "")).upper()
    return (_DEPLOYMENT_STATUS_PRIORITY.get(status, 99),
            str(deployment.get("deploymentId", "")))


@dataclass(frozen=True)
class DeploymentRecord:
    """Descriptive deployment metadata; never execution or eviction authority."""

    plan_id: str
    plan_digest: str
    creator: str
    service_name: str
    role_providers: Mapping[str, str] = field(default_factory=dict)
    artifact_references: Mapping[str, str] = field(default_factory=dict)
    readiness: Mapping[str, str] = field(default_factory=dict)


class LeaseOperation(str, Enum):
    PREPARE = "PREPARE"
    COMMIT = "COMMIT"
    ABORT = "ABORT"
    RENEW = "RENEW"
    RELEASE = "RELEASE"


@dataclass(frozen=True)
class LeaseOperationRequest:
    operation: LeaseOperation
    request_id: str
    plan_digest: str
    idempotency_key: str
    target_service_name: str
    lease_id: str = ""
    provider_epoch: str = ""
    resource_binding_schema: str = "ndnsf-di-binding-v1"
    resource_binding_proof: bytes = b""
    roles: tuple[str, ...] = ()
    expires_at_ms: int = 0
    schema: str = LEASE_CODEC_SCHEMA

    def to_bytes(self) -> bytes:
        payload = {
            "schema": self.schema,
            "targetServiceName": self.target_service_name,
            "operation": self.operation.value,
            "requestId": self.request_id,
            "planDigest": self.plan_digest,
            "idempotencyKey": self.idempotency_key,
        }
        # The security envelope is much larger than this control payload.
        # Omit fields whose v1 decoder defaults are already normative so a
        # Targeted lease operation remains below NDN's maximum packet size.
        if self.lease_id:
            payload["leaseId"] = self.lease_id
        if self.provider_epoch:
            payload["providerEpoch"] = self.provider_epoch
        if self.resource_binding_schema != "ndnsf-di-binding-v1":
            payload["resourceBindingSchema"] = self.resource_binding_schema
        if self.resource_binding_proof:
            payload["resourceBindingProof"] = base64.b64encode(
                self.resource_binding_proof
            ).decode("ascii")
        if self.roles:
            payload["roles"] = list(self.roles)
        if self.expires_at_ms:
            payload["expiresAtMs"] = self.expires_at_ms
        return json.dumps(payload, sort_keys=True, separators=(",", ":")).encode()

    @classmethod
    def from_bytes(cls, wire: bytes) -> "LeaseOperationRequest":
        payload = _decode_payload(wire)
        _require_schema(payload)
        try:
            operation = LeaseOperation(str(payload["operation"]))
            proof = base64.b64decode(
                str(payload.get("resourceBindingProof", "")), validate=True
            )
        except (KeyError, ValueError) as exc:
            raise ValueError("invalid lease operation request") from exc
        request = cls(
            operation=operation,
            request_id=str(payload.get("requestId", "")),
            plan_digest=str(payload.get("planDigest", "")),
            idempotency_key=str(payload.get("idempotencyKey", "")),
            target_service_name=str(payload.get("targetServiceName", "")),
            lease_id=str(payload.get("leaseId", "")),
            provider_epoch=str(payload.get("providerEpoch", "")),
            resource_binding_schema=str(
                payload.get("resourceBindingSchema", "ndnsf-di-binding-v1")
            ),
            resource_binding_proof=proof,
            roles=tuple(str(role) for role in payload.get("roles", [])),
            expires_at_ms=int(payload.get("expiresAtMs", 0) or 0),
        )
        if (
            not request.request_id
            or not request.plan_digest
            or not request.idempotency_key
            or not request.target_service_name
        ):
            raise ValueError("lease request is missing required binding fields")
        return request


@dataclass(frozen=True)
class LeaseOperationResponse:
    status: bool
    operation: LeaseOperation
    reason_code: str
    lease_id: str = ""
    provider_epoch: str = ""
    state: str = ""
    expires_at_ms: int = 0
    execution_deadline_ms: int = 0
    conflict_keys: tuple[str, ...] = ()
    retry_after_ms: int = 0
    schema: str = LEASE_CODEC_SCHEMA

    def to_bytes(self) -> bytes:
        return json.dumps(
            {
                "schema": self.schema,
                "status": self.status,
                "operation": self.operation.value,
                "reasonCode": self.reason_code,
                "leaseId": self.lease_id,
                "providerEpoch": self.provider_epoch,
                "state": self.state,
                "expiresAtMs": self.expires_at_ms,
                "executionDeadlineMs": self.execution_deadline_ms,
                "conflictKeys": list(self.conflict_keys),
                "retryAfterMs": self.retry_after_ms,
            },
            sort_keys=True,
            separators=(",", ":"),
        ).encode()

    @classmethod
    def from_bytes(cls, wire: bytes) -> "LeaseOperationResponse":
        payload = _decode_payload(wire)
        _require_schema(payload)
        try:
            operation = LeaseOperation(str(payload["operation"]))
        except (KeyError, ValueError) as exc:
            raise ValueError("invalid lease operation response") from exc
        return cls(
            status=bool(payload.get("status", False)),
            operation=operation,
            reason_code=str(payload.get("reasonCode", "")),
            lease_id=str(payload.get("leaseId", "")),
            provider_epoch=str(payload.get("providerEpoch", "")),
            state=str(payload.get("state", "")),
            expires_at_ms=int(payload.get("expiresAtMs", 0) or 0),
            execution_deadline_ms=int(payload.get("executionDeadlineMs", 0) or 0),
            conflict_keys=tuple(str(key) for key in payload.get("conflictKeys", [])),
            retry_after_ms=int(payload.get("retryAfterMs", 0) or 0),
        )


def _decode_payload(wire: bytes) -> dict[str, Any]:
    try:
        payload = json.loads(bytes(wire).decode())
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ValueError("malformed lease operation payload") from exc
    if not isinstance(payload, dict):
        raise ValueError("lease operation payload must be an object")
    return payload


def _require_schema(payload: Mapping[str, Any]) -> None:
    if payload.get("schema") != LEASE_CODEC_SCHEMA:
        raise ValueError("unsupported lease operation schema")


class LeaseTransport(Protocol):
    def request(self, provider: str, payload: bytes) -> bytes:
        ...


@dataclass(frozen=True)
class AuthenticatedLeaseResponse:
    payload: bytes
    data_name: str
    signer_certificate: str
    wire_digest: str

    def validate(self) -> None:
        LeaseOperationResponse.from_bytes(self.payload)
        if (not self.data_name or not self.signer_certificate
                or not self.wire_digest.startswith("sha256:")):
            raise ValueError("Targeted lease response lacks authenticated Data evidence")


class NdnsfLeaseTransport:
    """Carry lease operations over NDNSF's authenticated Targeted service path."""

    def __init__(
        self, service_user: Any, *, timeout_ms: int = 5000, retries: int = 2
    ) -> None:
        self._service_user = service_user
        self._timeout_ms = int(timeout_ms)
        self._retries = max(0, int(retries))
        self.last_authenticated_response: AuthenticatedLeaseResponse | None = None

    def request(self, provider: str, payload: bytes) -> bytes:
        error = "execution lease service failed"
        for attempt in range(self._retries + 1):
            try:
                response = self._service_user.request_service_targeted(
                    provider,
                    LEASE_SERVICE_NAME,
                    payload,
                    timeout_ms=self._timeout_ms,
                )
                if response.status:
                    authenticated = AuthenticatedLeaseResponse(
                        bytes(response.payload),
                        str(getattr(response, "data_name", "")),
                        str(getattr(response, "signer_certificate", "")),
                        str(getattr(response, "wire_digest", "")),
                    )
                    self.last_authenticated_response = authenticated
                    return authenticated.payload
                error = response.error or error
            except Exception as exc:
                error = str(exc) or error
            if attempt < self._retries:
                time.sleep(0.05 * (attempt + 1))
        raise RuntimeError(error)

    def request_authenticated(self, provider: str, payload: bytes) -> AuthenticatedLeaseResponse:
        self.request(provider, payload)
        assert self.last_authenticated_response is not None
        self.last_authenticated_response.validate()
        return self.last_authenticated_response


@dataclass(frozen=True)
class ProviderLeaseAssignment:
    provider: str
    roles: tuple[str, ...]
    resource_binding_proof: bytes
    resource_binding_schema: str = "ndnsf-di-binding-v1"


@dataclass(frozen=True)
class CommittedProviderLease:
    assignment: ProviderLeaseAssignment
    lease_id: str
    provider_epoch: str
    expires_at_ms: int
    conflict_keys: tuple[str, ...]
    commit_data_name: str = ""
    commit_signer_certificate: str = ""
    commit_wire_digest: str = ""


@dataclass(frozen=True)
class DistributedLeaseSet:
    request_id: str
    plan_digest: str
    service_name: str
    leases: tuple[CommittedProviderLease, ...]


class LeaseTransactionError(RuntimeError):
    def __init__(self, phase: str, provider: str, response: LeaseOperationResponse):
        super().__init__(f"{phase} failed for {provider}: {response.reason_code}")
        self.phase = phase
        self.provider = provider
        self.response = response


class PlanRevalidationError(RuntimeError):
    def __init__(self, provider: str, decision: PlanFeasibilityDecisionV1):
        reasons = ",".join(decision.reason_codes) or "PLAN_REVALIDATION_FAILED"
        super().__init__(
            f"plan revalidation {decision.decision} for {provider}: {reasons}")
        self.provider = provider
        self.decision = decision


class DistributedLeaseTransaction:
    """User-owned prepare-all/commit-all transaction over secured NDNSF calls."""

    def __init__(self, transport: LeaseTransport):
        self._transport = transport

    def acquire(
        self,
        *,
        request_id: str,
        plan_digest: str,
        service_name: str,
        assignments: Iterable[ProviderLeaseAssignment],
        expires_at_ms: int,
        capacity_wait_ms: int = 0,
        capacity_poll_ms: int = 100,
        reservation_ttl_ms: int = 0,
        telemetry_registry: ProviderTelemetryRegistry | None = None,
        feasibility_requirements_by_provider:
        Mapping[str, PlanFeasibilityRequirementsV1] | None = None,
    ) -> DistributedLeaseSet:
        assignments = tuple(assignments)
        deadline = time.monotonic() + max(0, capacity_wait_ms) / 1000.0
        attempt = 0
        while True:
            attempt += 1
            attempt_expires_at_ms = (
                int(time.time() * 1000) + max(1, int(reservation_ttl_ms))
                if reservation_ttl_ms > 0
                else expires_at_ms
            )
            try:
                return self._acquire_once(
                    request_id=request_id,
                    plan_digest=plan_digest,
                    service_name=service_name,
                    assignments=assignments,
                    expires_at_ms=attempt_expires_at_ms,
                    attempt=attempt,
                    telemetry_registry=telemetry_registry,
                    feasibility_requirements_by_provider=(
                        feasibility_requirements_by_provider
                    ),
                )
            except LeaseTransactionError as error:
                if (
                    error.response.reason_code != "LEASE_CAPACITY_REJECTED"
                    or capacity_wait_ms <= 0
                    or time.monotonic() >= deadline
                ):
                    raise
                delay_ms = error.response.retry_after_ms or max(1, capacity_poll_ms)
                remaining_s = deadline - time.monotonic()
                if remaining_s <= 0:
                    raise
                time.sleep(min(delay_ms / 1000.0, remaining_s))

    def _acquire_once(
        self,
        *,
        request_id: str,
        plan_digest: str,
        service_name: str,
        assignments: tuple[ProviderLeaseAssignment, ...],
        expires_at_ms: int,
        attempt: int,
        telemetry_registry: ProviderTelemetryRegistry | None,
        feasibility_requirements_by_provider:
        Mapping[str, PlanFeasibilityRequirementsV1] | None,
    ) -> DistributedLeaseSet:
        prepared: list[CommittedProviderLease] = []
        committed: list[CommittedProviderLease] = []
        try:
            for assignment in assignments:
                response = self._call(
                    assignment.provider,
                    LeaseOperationRequest(
                        operation=LeaseOperation.PREPARE,
                        request_id=request_id,
                        plan_digest=plan_digest,
                        idempotency_key=self._key(
                            "prepare", request_id, assignment.provider, str(attempt)
                        ),
                        target_service_name=service_name,
                        resource_binding_schema=assignment.resource_binding_schema,
                        resource_binding_proof=assignment.resource_binding_proof,
                        roles=assignment.roles,
                        expires_at_ms=expires_at_ms,
                    ),
                )
                if not response.status:
                    raise LeaseTransactionError("prepare", assignment.provider, response)
                prepared.append(
                    CommittedProviderLease(
                        assignment=assignment,
                        lease_id=response.lease_id,
                        provider_epoch=response.provider_epoch,
                        expires_at_ms=response.expires_at_ms,
                        conflict_keys=response.conflict_keys,
                    )
                )

            for lease in prepared:
                requirements = (feasibility_requirements_by_provider or {}).get(
                    lease.assignment.provider)
                if requirements is not None:
                    snapshot = (
                        telemetry_registry.get(lease.assignment.provider)
                        if telemetry_registry is not None else None
                    )
                    if snapshot is None:
                        decision = PlanFeasibilityDecisionV1(
                            decision="defer",
                            reason_codes=("TELEMETRY_REQUIRED",),
                            predicates=(),
                        )
                    else:
                        decision = evaluate_plan_feasibility(
                            snapshot,
                            requirements,
                            at_ms=int(time.time() * 1000),
                        )
                    if decision.decision != "reuse":
                        raise PlanRevalidationError(
                            lease.assignment.provider, decision)
                response = self._call(
                    lease.assignment.provider,
                    LeaseOperationRequest(
                        operation=LeaseOperation.COMMIT,
                        request_id=request_id,
                        plan_digest=plan_digest,
                        idempotency_key=self._key(
                            "commit", request_id, lease.assignment.provider, lease.lease_id
                        ),
                        target_service_name=service_name,
                        lease_id=lease.lease_id,
                        provider_epoch=lease.provider_epoch,
                    ),
                )
                if not response.status:
                    raise LeaseTransactionError(
                        "commit", lease.assignment.provider, response
                    )
                evidence = getattr(
                    self._transport, "last_authenticated_response", None)
                committed.append(replace(
                    lease,
                    commit_data_name=str(getattr(evidence, "data_name", "")),
                    commit_signer_certificate=str(getattr(
                        evidence, "signer_certificate", "")),
                    commit_wire_digest=str(getattr(evidence, "wire_digest", "")),
                ))
        except Exception:
            self._cleanup(request_id, plan_digest, service_name, prepared, committed)
            raise

        return DistributedLeaseSet(
            request_id, plan_digest, service_name, tuple(committed)
        )

    def run(self, *, execute: Callable[[DistributedLeaseSet], Any], **kwargs: Any) -> Any:
        lease_set = self.acquire(**kwargs)
        try:
            return execute(lease_set)
        finally:
            self.release(lease_set)

    def release(self, lease_set: DistributedLeaseSet) -> None:
        for lease in lease_set.leases:
            self._best_effort(
                lease.assignment.provider,
                LeaseOperationRequest(
                    operation=LeaseOperation.RELEASE,
                    request_id=lease_set.request_id,
                    plan_digest=lease_set.plan_digest,
                    idempotency_key=self._key(
                        "release",
                        lease_set.request_id,
                        lease.assignment.provider,
                        lease.lease_id,
                    ),
                    target_service_name=lease_set.service_name,
                    lease_id=lease.lease_id,
                    provider_epoch=lease.provider_epoch,
                ),
            )

    def _cleanup(
        self,
        request_id: str,
        plan_digest: str,
        service_name: str,
        prepared: Iterable[CommittedProviderLease],
        committed: Iterable[CommittedProviderLease],
    ) -> None:
        committed_ids = {lease.lease_id for lease in committed}
        for lease in prepared:
            operation = (
                LeaseOperation.RELEASE
                if lease.lease_id in committed_ids
                else LeaseOperation.ABORT
            )
            self._best_effort(
                lease.assignment.provider,
                LeaseOperationRequest(
                    operation=operation,
                    request_id=request_id,
                    plan_digest=plan_digest,
                    idempotency_key=self._key(
                        operation.value.lower(),
                        request_id,
                        lease.assignment.provider,
                        lease.lease_id,
                    ),
                    target_service_name=service_name,
                    lease_id=lease.lease_id,
                    provider_epoch=lease.provider_epoch,
                ),
            )

    def _call(
        self, provider: str, request: LeaseOperationRequest
    ) -> LeaseOperationResponse:
        wire_request = request.to_bytes()
        request_authenticated = getattr(
            self._transport, "request_authenticated", None
        )
        if callable(request_authenticated):
            authenticated = request_authenticated(provider, wire_request)
            # Authenticated transports own verification of the Data name,
            # signer certificate, wire digest and payload version.  Refuse to
            # silently downgrade them to the unauthenticated byte-only path.
            authenticated.validate()
            wire_response = authenticated.payload
        else:
            wire_response = self._transport.request(provider, wire_request)
        response = LeaseOperationResponse.from_bytes(wire_response)
        if response.operation is not request.operation:
            raise ValueError(
                "lease response operation does not match the current request"
            )
        return response

    def _best_effort(self, provider: str, request: LeaseOperationRequest) -> None:
        try:
            self._call(provider, request)
        except Exception:
            pass

    @staticmethod
    def _key(
        operation: str, request_id: str, provider: str, discriminator: str = ""
    ) -> str:
        suffix = f":{discriminator}" if discriminator else ""
        return f"{operation}:{request_id}:{provider}{suffix}"


class PythonExecutionLeaseProviderAdapter:
    """Python provider adapter over the canonical C++ lease table."""

    def __init__(
        self,
        provider_name: str,
        target_service_name: str,
        conflict_key_resolver: Callable[
            [LeaseOperationRequest, Mapping[str, str]], Iterable[str]
        ],
        *,
        provider_epoch: str = "",
        cleanup_interval_ms: int = 1000,
    ) -> None:
        self.provider_name = provider_name
        self.target_service_name = target_service_name
        self._table = ProviderExecutionLeaseTable(provider_epoch)
        self._conflict_key_resolver = conflict_key_resolver
        self._cleanup_interval_ms = max(0, int(cleanup_interval_ms))
        self._cleanup_stop = Event()
        self._cleanup_thread: Thread | None = None

    @property
    def provider_epoch(self) -> str:
        return self._table.provider_epoch

    @property
    def table(self) -> ProviderExecutionLeaseTable:
        return self._table

    def handle(self, context: Mapping[str, str], payload: bytes, now_ms: int) -> bytes:
        request = LeaseOperationRequest.from_bytes(payload)
        requester = str(context.get("requesterIdentity", ""))
        provider = str(context.get("providerName", ""))
        service = str(context.get("serviceName", ""))
        wire_request_id = str(context.get("requestId", ""))
        if (
            not requester
            or provider != self.provider_name
            or service != LEASE_SERVICE_NAME
            or not wire_request_id
            or request.target_service_name != self.target_service_name
        ):
            return LeaseOperationResponse(
                False, request.operation, "LEASE_BINDING_MISMATCH"
            ).to_bytes()

        if request.operation is LeaseOperation.PREPARE:
            lease = GenericExecutionLease()
            lease.provider_name = self.provider_name
            lease.requester_name = requester
            lease.request_id = request.request_id
            lease.service_name = self.target_service_name
            lease.plan_digest = request.plan_digest
            lease.resource_binding_schema = request.resource_binding_schema
            lease.resource_binding_proof = request.resource_binding_proof
            lease.conflict_keys = list(self._conflict_key_resolver(request, context))
            if not lease.conflict_keys:
                return LeaseOperationResponse(
                    False, request.operation, "LEASE_CAPACITY_REJECTED"
                ).to_bytes()
            lease.expires_at_ms = request.expires_at_ms
            lease.idempotency_key = request.idempotency_key
            result = self._table.prepare(lease, now_ms)
        elif request.operation is LeaseOperation.COMMIT:
            result = self._table.commit(
                request.lease_id,
                request.provider_epoch,
                requester,
                request.idempotency_key,
                now_ms,
            )
        elif request.operation is LeaseOperation.ABORT:
            result = self._table.abort(
                request.lease_id,
                request.provider_epoch,
                requester,
                request.idempotency_key,
                now_ms,
            )
        elif request.operation is LeaseOperation.RENEW:
            result = self._table.renew(
                request.lease_id,
                request.provider_epoch,
                requester,
                request.idempotency_key,
                now_ms,
                request.expires_at_ms,
            )
        else:
            result = self._table.release(
                request.lease_id,
                request.provider_epoch,
                requester,
                request.idempotency_key,
                now_ms,
            )
        return _response_from_native(request.operation, result).to_bytes()

    def start_periodic_cleanup(self, clock_ms: Callable[[], int] | None = None) -> None:
        if self._cleanup_interval_ms <= 0 or self._cleanup_thread is not None:
            return
        clock = clock_ms or (lambda: int(time.time() * 1000))

        def run() -> None:
            while not self._cleanup_stop.wait(self._cleanup_interval_ms / 1000.0):
                self._table.cleanup_expired(clock())

        self._cleanup_thread = Thread(
            target=run,
            name=f"ndnsf-di-lease-cleanup-{self.provider_name}",
            daemon=True,
        )
        self._cleanup_thread.start()

    def close(self) -> None:
        self._cleanup_stop.set()
        if self._cleanup_thread is not None:
            self._cleanup_thread.join(
                timeout=max(1.0, self._cleanup_interval_ms / 500.0))
            self._cleanup_thread = None


def register_python_execution_lease_service(
    service_provider: Any,
    adapter: PythonExecutionLeaseProviderAdapter,
    *,
    clock_ms: Callable[[], int] | None = None,
) -> None:
    """Register the Python adapter on the ordinary authenticated NDNSF service."""

    clock = clock_ms or (lambda: int(time.time() * 1000))
    service_provider.add_context_handler(
        LEASE_SERVICE_NAME,
        lambda context, payload: adapter.handle(context, payload, clock()),
    )
    adapter.start_periodic_cleanup(clock)


def _response_from_native(operation: LeaseOperation, result: Any) -> LeaseOperationResponse:
    lease = result.lease
    state = getattr(lease.state, "name", str(lease.state)).split(".")[-1]
    return LeaseOperationResponse(
        status=bool(result.status),
        operation=operation,
        reason_code=str(result.reason_code),
        lease_id=str(lease.lease_id),
        provider_epoch=str(lease.provider_epoch),
        state=state,
        expires_at_ms=int(lease.expires_at_ms),
        execution_deadline_ms=int(lease.execution_deadline_ms),
        conflict_keys=tuple(lease.conflict_keys),
        retry_after_ms=int(result.retry_after_ms),
    )


def discover_deployments(service_user: Any, service_name: str = "") -> list[dict[str, Any]]:
    """Read descriptive deployment records from NDNSD without granting authority."""

    try:
        service_user._native.pump(50)
    except Exception:
        pass
    deployments: list[dict[str, Any]] = []
    seen: set[str] = set()
    for entry in service_user.get_ndnsd_services():
        metadata = entry.get("serviceMetaInfo", {})
        if not isinstance(metadata, dict) or not metadata.get("deployments"):
            continue
        try:
            records = json.loads(str(metadata["deployments"]))
        except (TypeError, json.JSONDecodeError):
            continue
        for record in records if isinstance(records, list) else ():
            if not isinstance(record, dict):
                continue
            record_service = str(
                record.get("serviceName", record.get("service_name", ""))
            )
            deployment_id = str(
                record.get("deploymentId", record.get("deployment_id", ""))
            )
            if (
                deployment_id
                and deployment_id not in seen
                and (not service_name or record_service == service_name)
            ):
                seen.add(deployment_id)
                deployments.append(dict(record))
    rank = {"ACTIVE": 0, "IDLE": 1, "DISK_RESIDENT": 2, "EVICTED": 3}
    deployments.sort(
        key=lambda item: (
            rank.get(str(item.get("status", "")).upper(), 9),
            str(item.get("deploymentId", item.get("deployment_id", ""))),
        )
    )
    return deployments


def get_deployment(service_user: Any, deployment_id: str) -> dict[str, Any] | None:
    return next(
        (
            item
            for item in discover_deployments(service_user)
            if str(item.get("deploymentId", item.get("deployment_id", "")))
            == deployment_id
        ),
        None,
    )


def wait_deployment(
    service_user: Any,
    deployment_id: str,
    *,
    timeout_ms: int = 60000,
    target_status: str = "ACTIVE",
) -> dict[str, Any] | None:
    deadline = time.monotonic() + max(0, timeout_ms) / 1000.0
    while time.monotonic() < deadline:
        deployment = get_deployment(service_user, deployment_id)
        if deployment and str(deployment.get("status", "")) == target_status:
            return deployment
        time.sleep(0.1)
    return get_deployment(service_user, deployment_id)
