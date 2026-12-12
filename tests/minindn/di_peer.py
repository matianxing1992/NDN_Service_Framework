#!/usr/bin/env python3
"""Probe native Repo authorization from a request-scoped Core inspection role."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import tempfile
import threading

from ndn.encoding import Name
from ndnsf import (
    AckDecision, CollaborationRole, ProviderCapabilityHint, ServiceProvider, ServiceUser,
    encode_provider_capability_ack,
)
from py_repoclient import ArtifactHandle, ArtifactRepositoryApi, PersistentRepoClientConfig


SERVICE = "/Spec192/DI/Infer"
ROLE = "Inspect"
SLOTS = ("model", "input", "output")
BINDING_SCHEMA = "spec192-native-repo-inspection-v1"
MAX_BINDING_BYTES = 64 * 1024


def _wire(value: dict) -> bytes:
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def _event(marker: str, value: dict) -> None:
    print(marker + " " + _wire(value).decode(), flush=True)


def _identity(handle: ArtifactHandle) -> dict:
    reference = handle.reference
    return {"sha256": str(reference.content_digest), "size": int(reference.size_bytes)}


def _handles(wire: bytes) -> tuple[dict, dict]:
    if len(wire) > MAX_BINDING_BYTES:
        raise ValueError("Repo inspection bindings exceed the fixture budget")
    bindings = json.loads(wire)
    if (not isinstance(bindings, dict)
            or set(bindings) != {"schema", "role", "objects", "cache"}
            or bindings["schema"] != BINDING_SCHEMA or bindings["role"] != ROLE
            or not isinstance(bindings["objects"], dict)
            or set(bindings["objects"]) != set(SLOTS) or type(bindings["cache"]) is not bool):
        raise ValueError("unexpected Repo inspection bindings")
    handles = {slot: ArtifactHandle.from_json(bindings["objects"][slot]) for slot in SLOTS}
    if any(h.reference.digest_algorithm != "sha256" or not 0 < h.reference.size_bytes <= 4096
           for h in handles.values()):
        raise ValueError("Repo inspection requires bounded SHA-256 fixture objects")
    return bindings, handles


def _make_bindings(args: argparse.Namespace) -> int:
    wire = _wire({
        "schema": BINDING_SCHEMA, "role": ROLE, "cache": args.cache_artifacts,
        "objects": {slot: (args.handle_dir / f"{slot}-handle.json").read_text(encoding="utf-8")
                    for slot in SLOTS},
    }) + b"\n"
    _, handles = _handles(wire)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(wire)
    print(_wire({
        "mode": "bindings", "slots": list(SLOTS),
        "digests": {slot: "sha256:" + _identity(handle)["sha256"]
                    for slot, handle in handles.items()},
        "output_sha256": hashlib.sha256(wire).hexdigest(),
    }).decode())
    return 0


def _fetch(repo: ArtifactRepositoryApi, identity: str, handle: ArtifactHandle, destination: Path) -> dict:
    reference = _identity(handle)
    _event("SPEC193_DI_REPO_FETCH_BEGIN", {"identity": identity, "digest": reference["sha256"],
                                           "size": reference["size"]})
    try:
        repo.fetch_file(handle, destination, timeout_ms=30000)
    except Exception as error:
        _event("SPEC192_DI_REPO_FETCH_REJECTED", {
            "identity": identity, "error_type": type(error).__name__, "error": str(error),
            "destination_exists": destination.exists(),
        })
        raise
    payload = destination.read_bytes()
    observed = {"sha256": hashlib.sha256(payload).hexdigest(), "size": len(payload)}
    if observed != reference:
        raise ValueError("native Repo result differs from the bound artifact")
    _event("SPEC193_DI_REPO_FETCH_OK", {"identity": identity, "digest": observed["sha256"],
                                        "size": observed["size"]})
    return observed


def _cache_success(directory: Path, actual: dict[str, dict]) -> None:
    cache = Path(os.environ["NDNSF_ARTIFACT_CACHE_DIR"])
    for slot, observed in actual.items():
        name = "Spec192-DI-model" if slot == "model" else f"spec193-{slot}"
        target = cache / f"{name}-{observed['sha256'][:16]}" / f"{slot}.bin"
        target.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=target.parent) as temporary:
            staged = Path(temporary) / target.name
            shutil.copyfile(directory / f"{slot}.bin", staged)
            staged.replace(target)


def _serve_provider(args: argparse.Namespace) -> int:
    args.temp_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    provider = ServiceProvider(
        provider_id=args.provider_id, provider_prefix=args.provider_prefix,
        group=args.group, controller=args.controller, trust_schema=str(args.trust_schema),
        handler_threads=2, ack_threads=1,
    )
    # Use the independently authorized Repo identity on a separate native Face.
    repo_user = ServiceUser(group=args.group, controller=args.controller, user=args.repo_identity,
                            trust_schema=str(args.trust_schema), permission_wait_ms=20000)
    stopped = threading.Event()
    signal.signal(signal.SIGINT, lambda *_: stopped.set())
    signal.signal(signal.SIGTERM, lambda *_: stopped.set())

    def inspect(ctx, payload: bytes) -> None:
        try:
            if ctx.role != ROLE or ctx.assignment.role != ROLE:
                raise ValueError("Repo inspection was assigned to the wrong role")
            reference = json.loads(ctx.assignment.assignment_payload)
            if (not isinstance(reference, dict) or set(reference) != {"data_name", "size", "sha256"}
                    or not isinstance(reference["data_name"], str)
                    or type(reference["size"]) is not int
                    or not 0 < reference["size"] <= MAX_BINDING_BYTES):
                raise ValueError("invalid protected Repo inspection reference")
            name = reference["data_name"]
            if not ctx.requester_name or not Name.is_prefix(ctx.requester_name, name):
                raise ValueError("Repo inspection binding is outside its requester namespace")
            _event("SPEC193_DI_BINDINGS_SELECTED", {"request_id": ctx.session_id,
                                                    "requester": ctx.requester_name})
            wire = ctx.fetch_encrypted_large_data(name, SERVICE)
            if (wire is None or len(wire) != reference["size"]
                    or hashlib.sha256(wire).hexdigest() != reference["sha256"]):
                raise ValueError("Repo inspection binding does not match its protected reference")
            bindings, handles = _handles(wire)
            expected = json.loads(payload)
            if expected != {slot: _identity(h) for slot, h in handles.items()}:
                raise ValueError("request and assigned Repo handles differ")
            # Every request asks the Repo before touching retained cache files.
            # An authorized prior run cannot authorize a new reader.
            with tempfile.TemporaryDirectory(dir=args.temp_dir) as temp:
                root = Path(temp)
                actual = {slot: _fetch(repo, args.repo_identity, handles[slot], root / f"{slot}.bin")
                          for slot in SLOTS}
                if bindings["cache"]:
                    _cache_success(root, actual)
        except (OSError, RuntimeError, ValueError) as error:
            ctx.fail(str(error))
            return
        observed = {"provider": ctx.local_provider, "role": ctx.role, "artifacts": actual}
        _event("SPEC192_DI_PROVIDER_ARTIFACTS", observed)
        ctx.publish_final_response(_wire(observed))

    def acknowledge(_payload: bytes) -> AckDecision:
        capability = ProviderCapabilityHint(
            provider_name=provider.provider_identity, service_name=SERVICE,
            service_payload_schema="spec192-inspection-role-v1", service_payload={"role": ROLE},
        )
        return AckDecision(payload=encode_provider_capability_ack(capability))

    provider.add_collaboration_handler(SERVICE, [ROLE], inspect, ack_handler=acknowledge)
    repo_user.start()
    try:
        config = PersistentRepoClientConfig()
        config.service_prefix = args.repo_service
        repo = ArtifactRepositoryApi.make_persistent(
            repo_user, config, ack_timeout_ms=1500, timeout_ms=30000
        )
        provider.start()
        _event("SPEC192_DI_PROVIDER_SERVING", {
            "provider": provider.provider_identity, "boot_epoch": provider.provider_boot_epoch,
            "repo_identity": args.repo_identity,
        })
        stopped.wait()
    finally:
        provider.stop()
        repo_user.stop()
    return 0


def _request(args: argparse.Namespace) -> int:
    binding_wire = args.artifact_references.read_bytes()
    _, handles = _handles(binding_wire)
    expected = {slot: _identity(h) for slot, h in handles.items()}
    user = ServiceUser(group=args.group, controller=args.controller, user=args.requester,
                       trust_schema=str(args.trust_schema), permission_wait_ms=20000)
    user.start()
    try:
        published = user.publish_encrypted_large_data(
            SERVICE, binding_wire, object_label="repo-inspection",
            content_name={"kind": "material", "label": "repo-inspection"},
        )
        if not published.success or not published.manifest_name:
            raise RuntimeError("Repo inspection binding publication failed: " + published.error)
        _event("SPEC193_DI_BINDINGS_PUBLISHED", {"bytes": len(binding_wire)})
        reference = _wire({"data_name": published.manifest_name, "size": len(binding_wire),
                           "sha256": hashlib.sha256(binding_wire).hexdigest()})
        result = user.request_collaboration(
            SERVICE, _wire(expected),
            roles=[CollaborationRole(ROLE, service=SERVICE, assignment_payload=reference,
                                     terminal_response_owner=True)],
            key_scopes={}, ack_timeout_ms=1500, timeout_ms=60000,
        )
        if not result.status:
            if not args.expect_denied:
                raise RuntimeError("Repo inspection failed: " + str(result.error))
            _event("SPEC192_DI_REQUEST_FAILED", {"status": False, "error": result.error,
                                                 "request_id": result.request_id})
            return 0
        if args.expect_denied:
            raise RuntimeError("unauthorized Provider unexpectedly completed Repo inspection")
        response = json.loads(result.payload)
        if (response.get("artifacts") != expected or response.get("role") != ROLE
                or response.get("provider") != result.provider_identity):
            raise RuntimeError("Repo inspection response differs from admitted provider or artifacts")
        _event("SPEC192_DI_REQUEST_PASS", {"request_id": result.request_id,
                                           "provider": result.provider_identity,
                                           "artifacts": response["artifacts"]})
        return 0
    finally:
        user.stop()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    bindings = modes.add_parser("bindings")
    bindings.add_argument("--handle-dir", required=True, type=Path)
    bindings.add_argument("--output", required=True, type=Path)
    bindings.add_argument("--cache-artifacts", action="store_true")
    provider = modes.add_parser("provider")
    request = modes.add_parser("request")
    for mode in (provider, request):
        mode.add_argument("--group", required=True)
        mode.add_argument("--controller", required=True)
        mode.add_argument("--trust-schema", required=True, type=Path)
    provider.add_argument("--repo-service", required=True)
    provider.add_argument("--provider-id", required=True)
    provider.add_argument("--provider-prefix", required=True)
    provider.add_argument("--repo-identity", required=True)
    provider.add_argument("--temp-dir", required=True, type=Path)
    request.add_argument("--requester", required=True)
    request.add_argument("--artifact-references", required=True, type=Path)
    request.add_argument("--expect-denied", action="store_true")
    args = parser.parse_args()
    return {"bindings": _make_bindings, "provider": _serve_provider, "request": _request}[args.mode](args)


if __name__ == "__main__":
    raise SystemExit(main())
