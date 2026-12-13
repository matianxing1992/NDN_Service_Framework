"""Offline evidence for targeted probing and placement, independent of models."""

from __future__ import annotations

import json
import hashlib
import math
import re
from pathlib import Path
from typing import Any


def _evidence_fields(line: str) -> dict[str, str]:
    fields_text, marker, manifest_json = line.partition(" manifestJson=")
    fields = dict(re.findall(r"([A-Za-z][A-Za-z0-9_]*)=([^\s]+)", fields_text))
    if marker:
        fields["manifestJson"] = manifest_json
    return fields


def _evidence_records(text: str, marker: str) -> list[str]:
    return [line[line.index(marker):] for line in text.splitlines() if marker in line]



_PLACEMENT_REQUEST_MARKERS = (
    "NDNSF_DI_NATIVE_PLACEMENT_PROBE_DISPATCH ",
    "NDNSF_DI_NATIVE_PLACEMENT_CACHE_DISPATCH ",
    "NDNSF_DI_NATIVE_PLACEMENT_OBSERVATION_SNAPSHOT ",
    "NDNSF_DI_NATIVE_PLACEMENT_DECISION ",
)


class _EvidenceSnapshot:
    """Owned field parsing for one collection; JSON validation stays lazy."""

    def __init__(self, text: str):
        self._lines = tuple(text.splitlines())
        self._records = {}
        self._requests = None
        self._models = None

    def rows(self, marker: str, request_id: str) -> list[dict[str, str]]:
        if marker not in self._records:
            grouped = {}
            for line in self._lines:
                if marker in line:
                    row = _evidence_fields(line[line.index(marker):])
                    grouped.setdefault(row.get("requestId"), []).append(row)
            self._records[marker] = {
                key: tuple(rows) for key, rows in grouped.items()}
        return [dict(row) for row in self._records[marker].get(request_id, ())]

    def request_ids(self) -> list[str]:
        if self._requests is None:
            self._requests = tuple(dict.fromkeys(
                request for line in self._lines
                if any(marker in line for marker in _PLACEMENT_REQUEST_MARKERS)
                for request in [_evidence_fields(line).get("requestId", "")]
                if request))
        return list(self._requests)

    def model_rows(self, request_id: str | None = None) -> list[dict[str, str]]:
        if self._models is None:
            self._models = tuple(
                _evidence_fields(line) for line in self._lines
                if line.startswith("YOLO_NATIVE_REQUEST_RESULT "))
        return [dict(row) for row in self._models
                if request_id is None or row.get("request") == request_id]


def validate_native_probe_evidence(user_text: str, request_id: str) -> dict[str, Any]:
    return _validate_native_probe_evidence(_EvidenceSnapshot(user_text), request_id)


def _validate_native_probe_evidence(user_text: _EvidenceSnapshot, request_id: str) -> dict[str, Any]:
    """Validate targeted responses or qualified historical samples in fresh ACKs."""
    if not request_id:
        raise RuntimeError("SPEC196_NATIVE_REQUEST_ID_MISSING")
    dispatch = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_PROBE_DISPATCH ", request_id)
    dispatch = [row for row in dispatch if row.get("requestId") == request_id]
    cache_queries = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_CACHE_DISPATCH ", request_id)
    cache_responses = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_CACHE_RESPONSE ", request_id)
    cache_results = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_CACHE_RESULT ", request_id)
    query_by_observer = {row.get("observer"): row for row in cache_queries}
    result_by_observer = {row.get("observer"): row for row in cache_results}
    if (len(query_by_observer) != len(cache_queries) or
            len(result_by_observer) != len(cache_results) or
            set(query_by_observer) != set(result_by_observer) or
            any(not row.get("observer") or row.get("invocation") != "NDNSF_Targeted"
                for row in cache_queries) or
            any(row.get("status") not in ("hit", "miss") for row in cache_results) or
            any(row.get("observer") not in query_by_observer for row in cache_responses)):
        raise RuntimeError("SPEC199_NATIVE_CACHE_QUERY_INCOMPLETE")
    cache_hits = {observer for observer, row in result_by_observer.items()
                  if row["status"] == "hit"}
    for observer, query in query_by_observer.items():
        measurements = [row for row in dispatch if row.get("observer") == observer]
        replies = [row for row in cache_responses if row.get("observer") == observer]
        if (len(replies) > 1 or observer in cache_hits and
                (measurements or len(replies) != 1 or replies[0].get("status") != "accepted")):
            raise RuntimeError("SPEC199_NATIVE_CACHE_HIT_BINDING_INVALID")
        if observer not in cache_hits and (len(measurements) != 1 or any(
                measurements[0].get(field) != query.get(field)
                for field in ("attempt", "rttCount", "goodputEdgeCount", "rttPairs", "goodputEdges"))):
            raise RuntimeError("SPEC199_NATIVE_CACHE_FALLBACK_INVALID")
    if (any(not row.get("observer") or
                            row.get("invocation") != "NDNSF_Targeted" for row in dispatch) or
            len({row.get("observer") for row in dispatch}) != len(dispatch)):
        raise RuntimeError("SPEC196_NATIVE_TARGETED_DISPATCH_MISSING")
    requested_rtt: set[tuple[str, str, str]] = set()
    requested_goodput: set[tuple[str, str, str]] = set()
    service_rtt: set[tuple[str, str, str]] = set()
    service_goodput: set[tuple[str, str, str]] = set()
    for row in dispatch + [query_by_observer[observer] for observer in sorted(cache_hits)]:
        target_rtt = service_rtt if row["observer"] in cache_hits else requested_rtt
        target_goodput = service_goodput if row["observer"] in cache_hits else requested_goodput
        try:
            rtt_pairs = json.loads(row["rttPairs"])
            goodput_edges = json.loads(row["goodputEdges"])
            counts_match = (int(row["rttCount"]) == len(rtt_pairs) and
                            int(row["goodputEdgeCount"]) == len(goodput_edges))
        except (KeyError, TypeError, ValueError, json.JSONDecodeError) as error:
            raise RuntimeError("SPEC196_NATIVE_DISPATCH_EDGES_MISSING") from error
        if (not isinstance(rtt_pairs, list) or not isinstance(goodput_edges, list) or
                not counts_match):
            raise RuntimeError("SPEC196_NATIVE_DISPATCH_EDGE_COUNTS_MISMATCH")
        for pair in rtt_pairs:
            if not isinstance(pair, dict):
                raise RuntimeError("SPEC196_NATIVE_DISPATCH_RTT_PAIR_INVALID")
            target_rtt.add((row["observer"], str(pair.get("src_provider", "")),
                               str(pair.get("dst_provider", ""))))
        for edge in goodput_edges:
            if not isinstance(edge, dict):
                raise RuntimeError("SPEC196_NATIVE_DISPATCH_GOODPUT_EDGE_INVALID")
            target_goodput.add((row["observer"], str(edge.get("src_provider", "")),
                                   str(edge.get("dst_provider", ""))))
    if (any(not observer or not source or not target
            for observer, source, target in requested_rtt | requested_goodput | service_rtt | service_goodput) or
            (dispatch or cache_hits) and not (requested_rtt or requested_goodput or service_rtt or service_goodput)):
        raise RuntimeError("SPEC196_NATIVE_DISPATCH_HAS_NO_VALID_EDGES")
    responses = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_PROBE_RESPONSE ", request_id)
    responses = [row for row in responses if row.get("requestId") == request_id]
    if (len(responses) != len(dispatch) or
            any(row.get("status") != "accepted" for row in responses) or
            {row.get("observer") for row in responses} !=
            {row.get("observer") for row in dispatch}):
        raise RuntimeError("SPEC196_NATIVE_TARGETED_RESPONSE_INCOMPLETE")
    # A repeat is a distinct fresh-scope RPC, bounded to once per observer.
    # Keep the original one-round coverage checks above unchanged.
    remeasure = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_PROBE_REMEASURE_DISPATCH ", request_id)
    remeasure_responses = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_PROBE_REMEASURE_RESPONSE ", request_id)
    selected = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_PROBE_REMEASURE_SELECTED ", request_id)
    original_by_observer = {row["observer"]: row for row in dispatch}
    selected_by_observer = {row.get("observer"): row for row in selected}
    repeated_by_observer = {row.get("observer"): row for row in remeasure}
    if (len(selected_by_observer) != len(selected) or
            len(repeated_by_observer) != len(remeasure) or
            set(selected_by_observer) != set(repeated_by_observer) or
            not set(repeated_by_observer).issubset(original_by_observer) or
            len(remeasure_responses) != len(remeasure)):
        raise RuntimeError("SPEC201_NATIVE_REMEASUREMENT_BUDGET_INVALID")
    for observer, repeated in repeated_by_observer.items():
        original = original_by_observer[observer]
        selection = selected_by_observer[observer]
        replies = [row for row in remeasure_responses if row.get("observer") == observer]
        if (selection.get("reason") not in {
                "ARRIVAL_DISPERSION_UNSTABLE", "UNSTABLE_PACKET_TRAIN"} or
                selection.get("priorScopeDigest") != original.get("scopeDigest") or
                repeated.get("invocation") != "NDNSF_Targeted" or
                any(repeated.get(field) != original.get(field) for field in
                    ("attempt", "rttCount", "goodputEdgeCount", "rttPairs", "goodputEdges")) or
                not repeated.get("scopeDigest", "").startswith("sha256:") or
                repeated.get("scopeDigest") == original.get("scopeDigest") or
                not repeated.get("intentNonce") or
                repeated.get("intentNonce") == original.get("intentNonce") or
                len(replies) != 1 or replies[0].get("status") != "accepted" or
                any(replies[0].get(field) != repeated.get(field) for field in
                    ("scopeDigest", "intentNonce"))):
            raise RuntimeError("SPEC201_NATIVE_REMEASUREMENT_BINDING_INVALID")
    snapshot = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_OBSERVATION_SNAPSHOT ", request_id)
    accepted_snapshots = [row for row in snapshot
                          if row.get("requestId") == request_id and
                          row.get("status") == "accepted" and
                          row.get("snapshotDigest", "").startswith("sha256:")]
    if len(accepted_snapshots) != 1:
        raise RuntimeError("SPEC196_NATIVE_SNAPSHOT_MISSING")
    snapshot_row = accepted_snapshots[0]
    try:
        if int(snapshot_row["ageMs"]) < 0 or int(snapshot_row["expiresInMs"]) <= 0:
            raise ValueError("snapshot is stale")
        observed_rtt = json.loads(snapshot_row["activeProbeRttRows"])
        observed_goodput = json.loads(snapshot_row["activeProbeGoodputRows"])
    except (KeyError, TypeError, ValueError, json.JSONDecodeError) as error:
        raise RuntimeError("SPEC196_NATIVE_SNAPSHOT_FRESHNESS_OR_ROWS_INVALID") from error
    if (not isinstance(observed_rtt, list) or not isinstance(observed_goodput, list) or
            any(not isinstance(row, dict) for row in observed_rtt + observed_goodput)):
        raise RuntimeError("SPEC196_NATIVE_SNAPSHOT_ROWS_INVALID")
    rtt_rows = {(str(row.get("reported_by", "")),
                 str(row.get("src_provider", "")),
                 str(row.get("dst_provider", ""))) for row in observed_rtt}
    rtt_samples = []
    for row in observed_rtt:
        if "rtt_ms" not in row and "sample_digest" not in row:
            continue  # Historical summaries recorded only the endpoints.
        ms = row.get("rtt_ms")
        digest = row.get("sample_digest")
        source, target = row.get("src_provider"), row.get("dst_provider")
        if (not isinstance(source, str) or not source or source != row.get("reported_by") or
                not isinstance(target, str) or not target or source == target or
                type(ms) not in (int, float) or not math.isfinite(ms) or ms <= 0 or
                not isinstance(digest, str) or not re.fullmatch(r"sha256:[0-9a-f]{64}", digest)):
            raise RuntimeError("SPEC236_INVALID_PEER_RTT")
        rtt_samples.append((source, target, ms, digest))
    goodput_rows = {(str(row.get("reported_by", "")),
                     str(row.get("src_provider", "")),
                     str(row.get("dst_provider", ""))) for row in observed_goodput}
    goodput_samples = {(str(row.get("reported_by", "")),
                        str(row.get("src_provider", "")),
                        str(row.get("dst_provider", "")),
                        str(row.get("sample_digest", ""))) for row in observed_goodput}
    cache_rtt = set()
    cache_goodput = set()
    cached_rows = [row for row in observed_rtt + observed_goodput
                   if row.get("source_kind") == "ACK_CACHE"]
    bindings = {}
    allowed_rtt = set()
    allowed_goodput = set()
    if cached_rows or cache_hits:
        try:
            checked_at = int(snapshot_row["checkedAtMs"])
            offers = json.loads(snapshot_row["providerOfferBindings"])
            roster = json.loads(snapshot_row["providerRoster"])
            rtt_pairs = json.loads(snapshot_row["rttPairs"])
            goodput_edges = json.loads(snapshot_row["goodputEdges"])
            if (not isinstance(offers, list) or not isinstance(roster, list) or
                    len(set(roster)) != len(roster) or not isinstance(rtt_pairs, list) or
                    not isinstance(goodput_edges, list)):
                raise ValueError("invalid ACK roster")
            for offer in offers:
                provider = offer["provider"]
                if (provider in bindings or provider not in roster or
                        not offer["boot_epoch"] or offer["signer_identity"] != provider or
                        not offer["offer_digest"].startswith("sha256:") or
                        not offer["ack_wire_digest"].startswith("sha256:") or
                        not 0 < int(offer["captured_at_ms"]) <= checked_at < int(offer["expires_at_ms"]) or
                        checked_at - int(offer["captured_at_ms"]) > 5000):
                    raise ValueError("invalid fresh authenticated ACK binding")
                bindings[provider] = offer
            if set(bindings) != set(roster):
                raise ValueError("incomplete current boot roster")
            allowed_rtt = {(pair["src_provider"], pair["dst_provider"]) for pair in rtt_pairs}
            allowed_goodput = {(pair["src_provider"], pair["dst_provider"]) for pair in goodput_edges}
        except (KeyError, TypeError, ValueError, AttributeError) as error:
            raise RuntimeError("SPEC199_NATIVE_CACHED_ACK_BINDING_INVALID") from error
    consumed_service_rtt = set()
    consumed_service_goodput = set()
    for rows, requested, service_requested, consumed_service, allowed, cached in (
            (observed_rtt, requested_rtt, service_rtt, consumed_service_rtt, allowed_rtt, cache_rtt),
            (observed_goodput, requested_goodput, service_goodput, consumed_service_goodput, allowed_goodput, cache_goodput)):
        for row in rows:
            edge = (str(row.get("reported_by", "")), str(row.get("src_provider", "")),
                    str(row.get("dst_provider", "")))
            source_kind = row.get("source_kind", "TARGETED_RESPONSE")
            service_cached = source_kind == "TARGETED_RESPONSE" and edge in service_requested
            if source_kind == "TARGETED_RESPONSE" and not service_cached:
                if edge not in requested:
                    raise RuntimeError("SPEC196_NATIVE_PROBE_DATA_NOT_CONSUMED")
                continue
            if source_kind != "ACK_CACHE" and not service_cached:
                raise RuntimeError("SPEC199_NATIVE_SAMPLE_SOURCE_UNKNOWN")
            try:
                observer, source, target = edge
                captured = int(row["captured_at_ms"])
                expires = int(row["expires_at_ms"])
                offer = bindings[observer]
                if (not all(edge) or (source, target) not in allowed or source == target or
                        (not service_cached and (row["observer_peer"] != observer or
                         row["observer_boot_epoch"] != offer["boot_epoch"])) or
                        row["src_boot_epoch"] != bindings[source]["boot_epoch"] or
                        row["dst_boot_epoch"] != bindings[target]["boot_epoch"] or
                        (not service_cached and (not isinstance(row["topology_digest"], str) or
                         not row["topology_digest"].startswith("sha256:") or
                         row["topology_digest"] != offer["topology_digest"])) or
                        not 0 < captured <= checked_at < expires or
                        expires > (captured + 5000 if service_cached else
                                   min(captured + 5000, int(offer["expires_at_ms"]))) or
                        checked_at - captured > 5000 or
                        (rows is observed_rtt and observer != source) or
                        (rows is observed_goodput and observer != target)):
                    raise ValueError("cached sample binding or lifetime mismatch")
                if rows is observed_goodput:
                    train_rate = float(row["probe_train_goodput_mbps"])
                    if (row["probe_complete"] is not True or
                            row["probe_signature_valid"] is not True or
                            row["probe_source_timing_validated"] is not True or
                            row["probe_segments_sent"] != 16 or
                            row["probe_rate_status"] != "MEASURED_GOODPUT" or
                            not row["sample_digest"].startswith("sha256:") or
                            not math.isfinite(train_rate) or train_rate <= 0):
                        raise ValueError("unqualified dedicated train")
            except (KeyError, TypeError, ValueError, AttributeError) as error:
                raise RuntimeError("SPEC199_NATIVE_CACHED_SAMPLE_INVALID") from error
            (consumed_service if service_cached else cached).add(edge)
    if consumed_service_rtt != service_rtt or consumed_service_goodput != service_goodput:
        raise RuntimeError("SPEC199_NATIVE_CACHE_DATA_NOT_CONSUMED")
    if not rtt_rows and not goodput_rows or not dispatch and not cached_rows and not cache_hits:
        raise RuntimeError("SPEC196_NATIVE_PROBE_DATA_NOT_CONSUMED")
    return {
        "requestId": request_id,
        "probeDispatches": dispatch,
        "probeResponses": responses,
        "probeRemeasurements": remeasure,
        "probeRemeasurementResponses": remeasure_responses,
        "cacheQueryDispatches": cache_queries,
        "cacheQueryResponses": cache_responses,
        "cacheQueryResults": cache_results,
        "cachedServiceRttPairs": sorted(service_rtt),
        "cachedServiceGoodputEdges": sorted(service_goodput),
        "requestedRttPairs": sorted(requested_rtt),
        "requestedGoodputEdges": sorted(requested_goodput),
        "cachedAckRttPairs": sorted(cache_rtt),
        "cachedAckGoodputEdges": sorted(cache_goodput),
        "qualifiedGoodputEdges": sorted(requested_goodput | cache_goodput | service_goodput),
        "sampleSources": sorted({row.get("source_kind", "TARGETED_RESPONSE")
                                 for row in observed_rtt + observed_goodput}),
        "activeProbeRttRows": sorted(rtt_rows),
        "activeProbeRttSamples": sorted(rtt_samples),
        "activeProbeGoodputRows": sorted(goodput_rows),
        "activeProbeGoodputSamples": sorted(goodput_samples),
        "activeCachedAckGoodputSamples": sorted({
            (str(row.get("reported_by", "")), str(row.get("src_provider", "")),
             str(row.get("dst_provider", "")), str(row.get("sample_digest", "")))
            for row in observed_goodput if row.get("source_kind") == "ACK_CACHE"}),
        "activeCachedServiceGoodputSamples": sorted({
            (str(row.get("reported_by", "")), str(row.get("src_provider", "")),
             str(row.get("dst_provider", "")), str(row.get("sample_digest", "")))
            for row in observed_goodput if row.get("source_kind") == "TARGETED_RESPONSE" and
            (str(row.get("reported_by", "")), str(row.get("src_provider", "")),
             str(row.get("dst_provider", ""))) in service_goodput}),
        "snapshotDigest": snapshot_row["snapshotDigest"],
    }


def validate_native_placement_evidence(
        user_text: str, provider_text: str, expected_roles: list[str], *,
        expected_manifest_digest: str, probe_evidence: dict[str, Any],
        expected_score_mode: str | None = None) -> dict[str, Any]:
    return _validate_native_placement_evidence(
        _EvidenceSnapshot(user_text), _EvidenceSnapshot(provider_text), expected_roles,
        expected_manifest_digest=expected_manifest_digest, probe_evidence=probe_evidence,
        expected_score_mode=expected_score_mode)


def _validate_native_placement_evidence(
        user_text: _EvidenceSnapshot, provider_text: _EvidenceSnapshot, expected_roles: list[str], *,
        expected_manifest_digest: str, probe_evidence: dict[str, Any],
        expected_score_mode: str | None = None) -> dict[str, Any]:
    """Require the committed assignment to consume a verified targeted sample."""
    request_id = probe_evidence["requestId"]
    snapshot_row = {"snapshotDigest": probe_evidence.get("snapshotDigest", "")}
    requested_goodput = set(map(tuple, probe_evidence.get("qualifiedGoodputEdges",
                                                        probe_evidence.get("requestedGoodputEdges", []))))
    goodput_samples = set(map(tuple, probe_evidence.get("activeProbeGoodputSamples", [])))
    commits = user_text.rows("NDNSF_DI_NATIVE_SELECTION_COMMITTED ", request_id)
    commit = next((row for row in commits if row.get("requestId") == request_id), None)
    if commit is None:
        raise RuntimeError("SPEC196_NATIVE_SELECTION_COMMIT_MISSING")
    if not commit.get("attemptEpoch") or not commit.get("planDigest"):
        raise RuntimeError("SPEC196_NATIVE_SELECTION_COMMIT_INVALID")
    committed_manifest_digest = expected_manifest_digest
    if "manifestJson" in commit:
        try:
            manifest_bytes = commit["manifestJson"].encode("utf-8")
            manifest = json.loads(manifest_bytes)
            committed_manifest_digest = "sha256:" + hashlib.sha256(manifest_bytes).hexdigest()
            if (committed_manifest_digest != commit.get("manifestDigest") or
                    manifest.get("schema") != "ndnsf-di-canonical-model-manifest-v1" or
                    manifest.get("state") != "ACTIVE" or
                    manifest.get("metadata", {}).get("packageManifestDigest") != expected_manifest_digest):
                raise ValueError("manifest binding mismatch")
        except (ValueError, TypeError, AttributeError) as error:
            raise RuntimeError("SPEC196_NATIVE_COMMITTED_MANIFEST_INVALID") from error
    decisions = user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_DECISION ", request_id)
    decision_line = next((row for row in decisions if row.get("requestId") == request_id), None)
    if (decision_line is None or
            decision_line.get("strategy") != "native-observation-aware-v4"):
        raise RuntimeError("SPEC196_NATIVE_OBSERVATION_STRATEGY_MISSING")
    try:
        decision = json.loads(decision_line["decisionJson"])
    except (KeyError, TypeError, json.JSONDecodeError) as error:
        raise RuntimeError("SPEC196_NATIVE_DECISION_INVALID") from error
    if not isinstance(decision, dict):
        raise RuntimeError("SPEC196_NATIVE_DECISION_INVALID")
    if (decision.get("status") != "SCORED" or
            decision.get("snapshot_digest") != snapshot_row["snapshotDigest"] or
            decision.get("fallback_reason") != ""):
        raise RuntimeError("SPEC196_NATIVE_OBSERVATION_STRATEGY_FELL_BACK")
    if (expected_score_mode is not None and
            (decision.get("score_mode") != expected_score_mode or
             decision.get("score_is_end_to_end_latency") is not False)):
        raise RuntimeError("SPEC196_NATIVE_PLACEMENT_SCORE_MODE_MISMATCH")
    decision_placement = {
        str(row.get("role_key", "")): str(row.get("provider", ""))
        for row in decision.get("selected_assignments", []) if isinstance(row, dict)
    }
    if (set(decision_placement) != set(expected_roles) or
            any(not provider for provider in decision_placement.values())):
        raise RuntimeError("SPEC196_NATIVE_DECISION_PLACEMENT_INCOMPLETE")
    edge_costs = decision.get("edge_costs", [])
    probe_costs = []
    if isinstance(edge_costs, list):
        for cost in edge_costs:
            if not isinstance(cost, dict) or cost.get("rate_method") != "ACTIVE_PROBE_GOODPUT":
                continue
            source = str(cost.get("src_peer", ""))
            destination = str(cost.get("dst_peer", ""))
            sample_digest = str(cost.get("sample_digest", ""))
            producer_role = str(cost.get("producer_role", ""))
            consumer_role = str(cost.get("consumer_role", ""))
            try:
                goodput_mbps = float(cost.get("goodput_mbps"))
            except (TypeError, ValueError):
                continue
            if (not math.isfinite(goodput_mbps) or goodput_mbps <= 0 or
                    not any((observer, source, destination, sample_digest) in goodput_samples
                            for observer, src, dst in requested_goodput
                            if observer and src == source and dst == destination) or
                    decision_placement.get(producer_role) != source or
                    decision_placement.get(consumer_role) != destination):
                continue
            probe_costs.append(cost)
    if not probe_costs:
        raise RuntimeError("SPEC196_NATIVE_TARGETED_SAMPLE_NOT_USED_IN_SELECTED_COST")
    accepted = provider_text.rows("NDNSF_DI_NATIVE_SELECTION_ACCEPTED ", request_id)
    accepted = [row for row in accepted
                if row.get("requestId") == request_id and
                row.get("attemptEpoch") == commit.get("attemptEpoch") and
                row.get("planDigest") == commit.get("planDigest")]
    role_map = {row.get("role", ""): row.get("provider", "") for row in accepted}
    if (set(role_map) != set(expected_roles) or
            any(not provider for provider in role_map.values()) or
            role_map != decision_placement or
            any(row.get("manifestDigest") != committed_manifest_digest for row in accepted)):
        raise RuntimeError("SPEC196_NATIVE_FINAL_PLACEMENT_INCOMPLETE")
    return {
        "requestId": request_id,
        "attemptEpoch": commit["attemptEpoch"],
        "planDigest": commit["planDigest"],
        "placementDecision": decision,
        "qualifiedProbeCosts": probe_costs,
        "cachedAckProbeCosts": [cost for cost in probe_costs if any(
            (source, target, digest) == (cost.get("src_peer"), cost.get("dst_peer"), cost.get("sample_digest"))
            for observer, source, target, digest in probe_evidence.get("activeCachedAckGoodputSamples", []))],
        "cachedServiceProbeCosts": [cost for cost in probe_costs if any(
            (source, target, digest) == (cost.get("src_peer"), cost.get("dst_peer"), cost.get("sample_digest"))
            for observer, source, target, digest in probe_evidence.get("activeCachedServiceGoodputSamples", []))],
        "targetedProbeCosts": [cost for cost in probe_costs if not any(
            (source, target, digest) == (cost.get("src_peer"), cost.get("dst_peer"), cost.get("sample_digest"))
            for observer, source, target, digest in
            probe_evidence.get("activeCachedAckGoodputSamples", []) +
            probe_evidence.get("activeCachedServiceGoodputSamples", []))],
        "placementByRole": role_map,
    }


_CANDIDATE_COMPARISON_MARKER = "NDNSF_DI_PLAN_CANDIDATE_COMPARISON "


def native_candidate_comparison_rows(user_text: str) -> list[dict[str, Any]]:
    """Report what the planner's cross-candidate comparison decided.

    Spec 236 records one row per plan; a report that claims resource-driven
    placement needs this evidence next to the placement decision. Scalar fields
    retain their printed values. Newer receipts also include the scored
    candidates, which may be empty if every candidate had an incomplete score.
    """
    rows: list[dict[str, Any]] = []
    pending = {}
    for line in user_text.splitlines():
        if "NDNSF_DI_ADVICE " in line:
            fields = _evidence_fields(line[line.index("NDNSF_DI_ADVICE "):])
            request = fields["requestId"]
            if request in pending:
                raise ValueError("duplicate placement advice")
            pending[request] = fields
        if _CANDIDATE_COMPARISON_MARKER not in line:
            continue
        fields = _evidence_fields(line[line.index(_CANDIDATE_COMPARISON_MARKER):])
        request = fields.get("requestId", "")
        if not request:
            continue
        row = {
            "requestId": request,
            "candidates": fields.get("candidates", ""),
            "evaluated": fields.get("evaluated", ""),
            "policyDeadlineReached": fields.get("policyDeadlineReached", ""),
            "scoreAvailable": fields.get("scoreAvailable", ""),
            "firstFeasible": fields.get("firstFeasible", ""),
            "comparedWinner": fields.get("comparedWinner", ""),
            "agree": fields.get("agree", ""),
        }
        if "scoredCandidatesJson" in fields:
            row["scoredCandidates"] = json.loads(fields["scoredCandidatesJson"])
        advice = pending.pop(request, None)
        if advice:
            if advice["selected"] != row["comparedWinner"]:
                raise ValueError("advice does not match final winner")
            row["localWinner"] = advice["localWinner"]
            row["advice"] = {key: advice[key] for key in
                             ("version", "choice", "http", "status", "elapsedUs", "digest")}
            row["advice"]["usage"] = json.loads(advice["usage"])
            row["advice"]["permutation"] = json.loads(advice["permutation"])
        rows.append(row)
    return rows


def native_placement_request_ids(user_text: str) -> list[str]:
    """Return network request identities in their original log order."""
    markers = _PLACEMENT_REQUEST_MARKERS
    return list(dict.fromkeys(
        request for line in user_text.splitlines() if any(marker in line for marker in markers)
        for request in [_evidence_fields(line).get("requestId", "")] if request))


def collect_native_placement_evidence(
        user_text: str, provider_text: str, expected_roles: list[str], *,
        expected_manifest_digest: str, expected_score_mode: str | None = None,
        request_id: str | None = None
        ) -> dict[str, Any]:
    return _collect_native_placement_evidence(
        _EvidenceSnapshot(user_text), _EvidenceSnapshot(provider_text), expected_roles,
        expected_manifest_digest=expected_manifest_digest,
        expected_score_mode=expected_score_mode, request_id=request_id)


def _collect_native_placement_evidence(
        user_text: _EvidenceSnapshot, provider_text: _EvidenceSnapshot, expected_roles: list[str], *,
        expected_manifest_digest: str, expected_score_mode: str | None = None,
        request_id: str | None = None
        ) -> dict[str, Any]:
    """Report probe and placement boundaries without running a model oracle."""
    requests = user_text.request_ids()
    report: dict[str, Any] = {"boundaries": {}}
    if ((request_id is None and len(requests) != 1) or
            (request_id is not None and request_id not in requests)):
        for boundary in ("probe", "placement"):
            report["boundaries"][boundary] = {
                "status": "FAIL", "reason": "SPEC196_NATIVE_REQUEST_ID_AMBIGUOUS"}
        report["status"] = "FAIL"
        return report
    request_id = request_id if request_id is not None else requests[0]
    report["requestId"] = request_id
    probes: dict[str, Any] = {"requestId": request_id}
    try:
        probes = _validate_native_probe_evidence(user_text, request_id)
        report.update(probes)
        missing_rtt = (set(map(tuple, probes["requestedRttPairs"])) -
                       set(map(tuple, probes["activeProbeRttRows"])))
        missing_goodput = (set(map(tuple, probes["requestedGoodputEdges"])) -
                           set(map(tuple, probes["activeProbeGoodputRows"])))
        probe_boundary = {
            "status": "FAIL" if missing_rtt or missing_goodput else "PASS",
            "missingRttRows": len(missing_rtt),
            "missingGoodputRows": len(missing_goodput),
        }
        if missing_rtt or missing_goodput:
            probe_boundary["reason"] = "SPEC196_NATIVE_REQUESTED_PROBE_SAMPLES_MISSING"
        report["boundaries"]["probe"] = probe_boundary
    except (RuntimeError, TypeError, ValueError, KeyError) as error:
        report["boundaries"]["probe"] = {"status": "FAIL", "reason": str(error)}
    try:
        placement = _validate_native_placement_evidence(
            user_text, provider_text, expected_roles,
            expected_manifest_digest=expected_manifest_digest,
            probe_evidence=probes, expected_score_mode=expected_score_mode)
        report.update(placement)
        report["boundaries"]["placement"] = {"status": "PASS"}
    except (RuntimeError, TypeError, ValueError, KeyError) as error:
        report["boundaries"]["placement"] = {"status": "FAIL", "reason": str(error)}
        # Preserve the actual score mode/fallback even when qualification fails.
        for row in user_text.rows("NDNSF_DI_NATIVE_PLACEMENT_DECISION ", request_id):
            if row.get("requestId") == request_id:
                try:
                    report["placementDecision"] = json.loads(row["decisionJson"])
                except (KeyError, TypeError, ValueError):
                    pass
    report["status"] = ("PASS" if all(row["status"] == "PASS"
                                    for row in report["boundaries"].values()) else "FAIL")
    return report


def _elapsed_ms(log, marker, request, field, start, finish):
    """A single ordered interval on one actor's monotonic clock."""
    stamps = {}
    for event in log.rows(marker, request):
        key = event.get(field)
        if key in (start, finish):
            if key in stamps:
                raise ValueError('ambiguous timing boundary: ' + key)
            stamps[key] = int(event['steady_us'])
    if stamps[finish] < stamps[start]:
        raise ValueError('inverted timing boundary')
    return (stamps[finish] - stamps[start]) / 1000


def _backend_ms(epoch):
    # Pipeline stages have one runner. A tensor rank has one entry per
    # subgraph. The last execution is also present in the latter list.
    entries = epoch.get('stepBackendExecutions') or [epoch['lastBackendExecution']]
    total = 0
    for entry in entries:
        elapsed = entry['finishedSteadyNs'] - entry['startedSteadyNs']
        if not entry['completed'] or elapsed <= 0:
            raise ValueError('incomplete backend timing')
        total += elapsed
    return total / 1e6


def _verified_cpu_pair(directory, transcript, boots):
    """Bind an offline reference receipt to a unique, frozen deployment."""
    prefix = 'SPEC220_CPP_MODEL_REFERENCE_PASS '
    receipt, = [json.loads(line[len(prefix):]) for line in transcript.read_text().splitlines()
                if line.startswith(prefix)]
    state, = (directory / 'state').glob('*/state.json')
    state = json.loads(state.read_text())
    evidence = (directory / 'evidence' / state['deployment_id'] / state['boot_id'])
    if (state['boot_id'] != receipt['bootId'] or receipt['bootId'] in boots or
            state['configuration_sha256'] != receipt['configurationSha256'] or
            receipt['cleanup'] != 'ZERO_NONFORCED' or
            receipt['modelReference']['executionProvider'] != 'CPUExecutionProvider' or
            evidence.resolve() != Path(state['evidence_root']).resolve()):
        raise ValueError('unmatched calibration receipt')
    boots.add(receipt['bootId'])
    config = json.loads((evidence / 'configuration.json').read_text())
    frozen = json.dumps(config, sort_keys=True, separators=(',', ':')).encode()
    if hashlib.sha256(frozen).hexdigest() != receipt['configurationSha256']:
        raise ValueError('calibration configuration mismatch')
    return receipt, evidence, config


def cpu_calibration(pairs, cpu, input_limit, context_limit):
    """Aggregate already qualified fixed cold/warm pairs, never live offers."""
    from statistics import median

    identity = None
    boots = set()
    timings = {}
    results = []
    for directory, transcript in pairs:
        receipt, evidence, config = _verified_cpu_pair(directory, transcript, boots)
        requester = config['requester']
        if (config['platform']['kind'] != 'minindn' or
                'placement_strategy' in requester['request'] or
                not requester['request']['independent_requests']):
            raise ValueError('calibration requires independent fixed MiniNDN requests')
        catalog = requester['catalog']
        model = catalog['model']
        # Planning graph digests vary with the cut. Compare the source itself.
        source = (model['content_digest'], model['precision'], model['quantization_subtype'],
                  catalog['source']['canonical_graph_digest'], catalog['source']['initializer_digest'],
                  requester['request']['tokenizer_digest'])
        cold, warm = receipt['modelReference']['rounds']
        if (cold['inputTokens'] != warm['inputTokens'] or cold['tokenIds'] != warm['tokenIds'] or
                cold['requestId'] == warm['requestId'] or len(cold['tokenIds']) < 2 or
                cold['inputTokens'] > input_limit or
                cold['inputTokens'] + len(cold['tokenIds']) > context_limit):
            raise ValueError('calibration pair has incompatible token workloads')
        client = _EvidenceSnapshot((evidence / 'requester.log').read_text())
        for turn in (cold, warm):
            results.append(_elapsed_ms(client, 'NDNSF_PHASE_TIMING ', turn['requestId'], 'phase',
                                       'finalResponseProcessingBegin', 'finalResponseProcessingEnd'))
        remaining = set(cold['selectedRoles'])
        if not remaining or remaining != set(warm['selectedRoles']):
            raise ValueError('calibration role set changed')
        for actor in config['actors']:
            if actor['kind'] != 'provider':
                continue
            name = actor['id']
            affinity, = [row['cpu_affinity'] for row in state['launches'] if row['id'] == name]
            if len(affinity) != 1:
                raise ValueError('calibration requires one pinned CPU per Provider')
            records = (evidence / (name + '-statistics.jsonl')).read_text().splitlines()
            rows = [r for r in map(json.loads, records) if r['type'] == 'request']
            if not rows:
                continue
            if len(rows) != 2:
                raise ValueError('calibration needs one role per Provider and request')
            if rows[0]['role'] != rows[1]['role'] or rows[0]['role'] not in remaining:
                raise ValueError('calibration role assignment changed')
            remaining.remove(rows[0]['role'])
            log = _EvidenceSnapshot((evidence / (name + '.log')).read_text())
            for row, turn, phase in zip(rows, (cold, warm), ('cold_ms', 'warm_ms')):
                execution = row['finalExecutionEvidence']
                current = (*source, execution['runtimeVersion'])
                if identity is None:
                    identity = current
                role = row['role']
                selected = turn['selectedRoles'][role]
                if (identity != current or execution['runnerKind'] != 'onnxruntime-cpu' or
                        row['requestId'] != turn['requestId'] or
                        row['planDigest'] != turn['planDigest'] or
                        row['providerBootId'] != selected['boot'] or
                        row['provider'] != selected['provider'] or
                        row['admittedArtifactDigest'] != selected['artifact'] or
                        cold['selectedRoles'][role] != warm['selectedRoles'][role]):
                    raise ValueError('calibration execution binding mismatch')
                request = row['requestId']
                reuse = [item for item in log.rows('NDNSF_DI_PROVIDER_PREPARATION ', request)
                         if item['phase'] == 'RUNNER_REUSE_HIT']
                if len(reuse) != int(turn is warm):
                    raise ValueError('calibration pair does not have cold then warm sessions')
                elapsed = _elapsed_ms(log, 'NDNSF_DI_PROVIDER_STAGE ', request, 'stage',
                                      'ASSEMBLY_STARTED', 'RUNNER_READY')
                layers = selected['end'] - selected['begin']
                degree = selected['tensorDegree'] or 1
                series = timings.setdefault(degree, dict(cold_ms=[], warm_ms=[],
                                           prefill_ms_per_layer=[], decode_ms_per_layer=[]))
                epochs = row['runtimeMetrics']
                if layers <= 0 or len(epochs) != len(turn['tokenIds']):
                    raise ValueError('incomplete calibration execution')
                series[phase].append(elapsed)
                series['prefill_ms_per_layer'].append(_backend_ms(epochs[0]) / layers)
                series['decode_ms_per_layer'].extend(_backend_ms(e) / layers for e in epochs[1:])
        if remaining:
            raise ValueError('missing calibration role')
    if not timings or not cpu or not 0 < input_limit < context_limit:
        raise ValueError('empty or invalid calibration domain')
    return dict(schema='ndnsf-di-cpu-calibration-v1', unit='ms', threads=1,
                source_digest=identity[0], precision=identity[1], quantization=identity[2],
                backend='onnxruntime-cpu', cpu=cpu, max_input_tokens=input_limit,
                max_context_tokens=context_limit, result_ms=median(results),
                rows=[dict(degree=degree, samples=len(series['prefill_ms_per_layer']),
                           **{key: median(data) for key, data in series.items()})
                      for degree, series in sorted(timings.items())])


PLACEMENT_FEATURES = ('input_tokens', 'generated_tokens', 'roles', 'control_ms', 'prepare_ms',
                      'prefill_ms', 'decode_ms', 'peer_rtt_ms', 'missing_link')


def _cost_sample(log, turn, calibration_digest):
    """Read the selected candidate only. Never assign its label to other mappings."""
    request = turn['requestId']
    event, = log.rows('NDNSF_DI_NATIVE_PLACEMENT_DECISION ', request)
    decision = json.loads(event['decisionJson'])
    snapshot, = log.rows('NDNSF_DI_NATIVE_PLACEMENT_OBSERVATION_SNAPSHOT ', request)
    if (snapshot['status'] != 'accepted' or snapshot['snapshotDigest'] != decision['snapshot_digest']
            or decision['score_mode'] != 'request-cost' or decision['status'] != 'SCORED'
            or decision['truncated']):
        raise ValueError('incomplete analytical placement')
    prices = [row for row in log.rows('NDNSF_DI_REQUEST_COST ', request)
              if row['candidate'] == decision['candidate_digest'] and row['status'] == 'SCORED']
    tokens = len(turn['tokenIds'])
    if not prices or not tokens or any(int(row['tokens']) != tokens for row in prices):
        raise ValueError('generation length differs from the analytical prediction')
    mapping = {role: item['provider'] for role, item in turn['selectedRoles'].items()}
    assignments = decision['selected_assignments']
    if (not mapping or len(assignments) != len(mapping) or
            {a['role_key']: a['provider'] for a in assignments} != mapping or
            any(a['backend'] != 'onnxruntime-cpu' for a in assignments)):
        raise ValueError('selected roles differ from reference')
    measured = _elapsed_ms(log, 'NDNSF_PHASE_TIMING ', request, 'phase',
                           'selectionCommitted', 'finalResponseProcessingEnd')
    features = dict(input_tokens=turn['inputTokens'], generated_tokens=tokens, roles=len(mapping),
                    control_ms=decision['control_path_ms'], prepare_ms=decision['prepare_ms'],
                    prefill_ms=decision['prefill_ms'], decode_ms=decision['decode_ms'],
                    peer_rtt_ms=decision['peer_rtt_max_ms'], missing_link=0)
    return dict(fold='train', status='verified', calibration_digest=calibration_digest,
                group=[decision['snapshot_digest'], decision['candidate_digest']],
                mapping=mapping, request_id=request, plan_digest=turn['planDigest'],
                measured_ms=measured, predicted_ms=decision['score_ms'], features=features)


def _training_reference(receipt, config, evidence, digest, source):
    requester = config['requester']
    settings = requester['request']
    if (config['platform']['kind'] != 'minindn' or not settings['independent_requests'] or
            settings.get('placement_advisor') != 'shadow' or
            settings.get('placement_score_mode') != 'request-cost' or
            settings['placement_calibration']['sha256'] != digest or
            requester['catalog']['model']['content_digest'] != source):
        raise ValueError('training profile mismatch')
    first, second = receipt['modelReference']['rounds']
    if (first['requestId'] == second['requestId'] or first['tokenIds'] != second['tokenIds']
            or first['inputTokens'] != second['inputTokens']):
        raise ValueError('incompatible training pair')
    log = _EvidenceSnapshot((evidence / 'requester.log').read_text())
    return log, first, second


def cost_training_rows(pairs, calibration):
    """Extract new training deployments with exact native prices, before fitting."""
    digest = 'sha256:' + hashlib.sha256(calibration).hexdigest()
    source = json.loads(calibration)['source_digest']
    boots, rows = set(), []
    for directory, transcript in pairs:
        receipt, evidence, config = _verified_cpu_pair(directory, transcript, boots)
        log, first, second = _training_reference(receipt, config, evidence, digest, source)
        for turn in (first, second):
            row = _cost_sample(log, turn, digest)
            rows.append(dict(row, boot=receipt['bootId'], config=receipt['configurationSha256']))
    return rows


def _fixed_cold_condition(directory, config):
    """Compare the actual inputs and resource contracts, excluding ephemeral identities."""
    requester = config['requester']
    turn = requester['turns'][0]
    root = (directory / 'inputs').resolve()
    paths = [Path(turn[name]).resolve() for name in ('input_file', 'options_file')]
    if any(path.parent != root or not 0 < path.stat().st_size <= 4194304 for path in paths):
        raise ValueError('invalid training inputs')
    options = json.loads(paths[1].read_bytes())
    options.pop('generationId', None)
    providers = {}
    for actor in config['actors']:
        if actor['kind'] == 'provider':
            params = actor['parameters']
            if params['offer-backend'] != 'onnxruntime-cpu':
                raise ValueError('rank training requires CPU providers')
            limits = {k: v for k, v in params.items() if k.startswith('limit-') or k in (
                'disk-media', 'nic-interface', 'offer-can-provision', 'admission-lease-ttl-ms')}
            providers[actor['identity']] = (actor['node'], actor['resources'], limits)
    return (config['platform']['kind'], config['platform']['topology_sha256'],
            config['platform']['egress'], config['cpu_placement'], providers,
            requester['request']['tokenizer_digest'], requester['catalog']['model']['content_digest'],
            hashlib.sha256(paths[0].read_bytes()).hexdigest(), options)


def _rank_sample(rows, turn, snapshot, measured, digest, fixed):
    """Label only the exact cold placement repriced in a single shadow snapshot."""
    mapping = turn['selectedRoles']
    if not mapping or {key: item['provider'] for key, item in mapping.items()} != fixed:
        raise ValueError('executed rank mapping differs from fixed deployment')
    expected = {role: dict(backend='onnxruntime-cpu', provider=item['provider'],
                           artifact=item['artifact'], begin=item['begin'], end=item['end'])
                for role, item in mapping.items()}
    matches = [row for row in rows if row['snapshot'] == snapshot and row['mapping'] == expected]
    if not matches:
        return None
    match, = matches
    features = match['features']
    if (not match['candidate'] or len(features) != len(PLACEMENT_FEATURES) or features[-1] != 0 or
            features[:3] != [turn['inputTokens'], len(turn['tokenIds']), len(expected)]):
        raise ValueError('unmatched rank placement features')
    return dict(fold='train', status='verified', calibration_digest=digest,
                group=[snapshot, match['candidate'], len(expected)],
                mapping={key: v['provider'] for key, v in expected.items()},
                features=dict(zip(PLACEMENT_FEATURES, features)), predicted_ms=match['predicted_ms'],
                measured_ms=measured, request_id=turn['requestId'], plan_digest=turn['planDigest'])


def rank_training_rows(pairs, calibration):
    """Pair cold controlled executions with decisions from the same reference ACK set."""
    digest = 'sha256:' + hashlib.sha256(calibration).hexdigest()
    source = json.loads(calibration)['source_digest']
    boots, anchors, results = set(), {}, []
    for anchor, reference, directory, transcript in pairs:
        if (anchor, reference) not in anchors:
            receipt, evidence, config = _verified_cpu_pair(anchor, reference, boots)
            log, first, _ = _training_reference(receipt, config, evidence, digest, source)
            snapshot = _cost_sample(log, first, digest)['group'][0]
            alternatives = [json.loads(item['row']) for item in log.rows(
                'NDNSF_DI_PLACEMENT_ALTERNATIVE ', first['requestId'])]
            anchors[anchor, reference] = (_fixed_cold_condition(anchor, config), first, snapshot,
                                          alternatives, receipt['bootId'])
        condition, first, snapshot, alternatives, boot = anchors[anchor, reference]
        receipt, evidence, config = _verified_cpu_pair(directory, transcript, boots)
        turn, _ = receipt['modelReference']['rounds']
        if (not config['requester']['request']['independent_requests'] or
                _fixed_cold_condition(directory, config) != condition or
                turn['tokenIds'] != first['tokenIds'] or not turn['tokenIds']):
            raise ValueError('unmatched rank execution')
        log = _EvidenceSnapshot((evidence / 'requester.log').read_text())
        measured = _elapsed_ms(log, 'NDNSF_PHASE_TIMING ', turn['requestId'], 'phase',
                               'selectionCommitted', 'finalResponseProcessingEnd')
        fixed = config['requester'].get('fixed_placement', {}).get('role_providers')
        row = _rank_sample(alternatives, turn, snapshot, measured, digest, fixed)
        if row is not None:
            results.append(dict(row, boot=receipt['bootId'], reference_boot=boot,
                                config=receipt['configurationSha256']))
    if not results:
        raise ValueError('no matched rank executions')
    return results


def fit_placement_weights(data: bytes, mode: str, calibration: bytes) -> dict:
    """Fit ridge residuals or pairwise ranking on aligned training measurements only."""
    import itertools
    import statistics

    rows = json.loads(data)
    if mode not in ('learned-cost', 'linear-rank') or not isinstance(rows, list) or len(rows) < 2:
        raise ValueError('insufficient placement training data')
    cal = 'sha256:' + hashlib.sha256(calibration).hexdigest()
    rank = mode == 'linear-rank'
    samples = []
    for row in rows:
        if (row['fold'] != 'train' or row['status'] != 'verified' or
                row['calibration_digest'] != cal or not row['group'] or not row['mapping']):
            raise ValueError('unverified or mismatched placement training data')
        features = [row['features'][key] for key in PLACEMENT_FEATURES]
        times = [row['measured_ms'], row['predicted_ms']]
        if (any(type(x) not in (int, float) or not math.isfinite(x) or x < 0
                for x in features + times) or not min(times)):
            raise ValueError('invalid training sample')
        samples.append(features)

    columns = list(zip(*samples))
    mean = list(map(statistics.mean, columns))
    scale = [statistics.pstdev(col) or 1.0 for col in columns]
    normalized = [[(x - m) / s for x, m, s in zip(row, mean, scale)] for row in samples]
    if rank:
        # A group binds the same snapshot, layout, workload and prefix depth.
        design, labels = [], []
        for i, j in itertools.combinations(range(len(rows)), 2):
            a, b = rows[i], rows[j]
            if (a['group'] != b['group'] or a['mapping'] == b['mapping'] or
                    a['measured_ms'] == b['measured_ms']):
                continue
            design.append([x - y for x, y in zip(normalized[i], normalized[j])])
            labels.append(1.0 if a['measured_ms'] > b['measured_ms'] else -1.0)
        if not design:
            raise ValueError('no aligned placement ranking pairs')
        intercept = low = high = 0.0
    else:
        design = normalized
        residuals = [math.log(row['measured_ms'] / row['predicted_ms']) for row in rows]
        intercept = statistics.mean(residuals)
        low, high = min(residuals), max(residuals)
        labels = [value - intercept for value in residuals]

    # Full-batch deterministic ridge regression with lambda=1.
    import numpy as np
    matrix = np.asarray(design, dtype=float)
    weights = np.linalg.solve(matrix.T @ matrix + np.eye(len(columns)), matrix.T @ labels)
    if not np.isfinite(weights).all():
        raise ValueError('non-finite placement weights')
    return dict(schema='ndnsf-di-placement-linear-v1', mode=mode, calibration_digest=cal,
                training_digest='sha256:' + hashlib.sha256(data).hexdigest(),
                features=[dict(name=name, mean=m, scale=s, min=min(col), max=max(col),
                               weight=float(weight))
                          for name, m, s, col, weight in
                          zip(PLACEMENT_FEATURES, mean, scale, columns, weights)],
                intercept=intercept, minimum_log_ratio=low, maximum_log_ratio=high)


if __name__ == '__main__':
    import argparse
    parser = argparse.ArgumentParser(description='Summarize verified CPU calibration pairs')
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--fit', choices=['linear-rank', 'learned-cost'])
    parser.add_argument('--training', type=Path)
    parser.add_argument('--calibration', type=Path)
    source.add_argument('--rank-pair', nargs=4, type=Path, action='append',
                        metavar=('SHADOW_ROOT', 'SHADOW_LOG', 'FIXED_ROOT', 'FIXED_LOG'))
    source.add_argument('--training-pair', nargs=2, type=Path, action='append',
                        metavar=('DEPLOYMENT_ROOT', 'VERIFICATION_LOG'))
    source.add_argument('--pair', nargs=2, type=Path, action='append',
                        metavar=('DEPLOYMENT_ROOT', 'VERIFICATION_LOG'))
    parser.add_argument('--cpu')
    parser.add_argument('--max-input', type=int)
    parser.add_argument('--max-context', type=int)
    args = parser.parse_args()
    if args.rank_pair:
        if not args.calibration:
            parser.error('--rank-pair requires --calibration')
        result = rank_training_rows(args.rank_pair, args.calibration.read_bytes())
    elif args.training_pair:
        if not args.calibration:
            parser.error('--training-pair requires --calibration')
        result = cost_training_rows(args.training_pair, args.calibration.read_bytes())
    elif args.fit:
        if not args.training or not args.calibration:
            parser.error('--fit requires --training and --calibration')
        result = fit_placement_weights(args.training.read_bytes(), args.fit,
                                       args.calibration.read_bytes())
    else:
        if not args.cpu or not args.max_input or not args.max_context:
            parser.error('--pair requires --cpu, --max-input and --max-context')
        result = cpu_calibration(args.pair, args.cpu, args.max_input, args.max_context)
    print(json.dumps(result,
                     allow_nan=False, sort_keys=True, separators=(',', ':')))
