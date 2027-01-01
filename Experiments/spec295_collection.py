"""Bind one v7 experiment to native sampling and check its execution receipts."""

import hashlib
import json
import math
import re
from fractions import Fraction


def _require(condition, reason):
    if not condition:
        raise ValueError("SPEC295_COLLECTION_" + reason)


def _digest(data):
    return "sha256:" + hashlib.sha256(data).hexdigest()


def sampling_request(row, initial, attempts, *, purpose="primary", budget=4096, batch=0):
    """Attempt history includes failed executions. Never redraw a failed prediction."""
    _require(row["schema"] == "spec295-r14-design-v7" and row["split"] in ("train", "val")
             and not {"automatic", "candidates"}.intersection(row), "DESIGN")
    spec = row["sampling"]
    _require(spec["mode"] == "RANDOM_FEASIBLE" and spec["frozen_only"] is False, "MODE")
    initial_digest = _digest(json.dumps(initial, sort_keys=True, separators=(",", ":"),
                                        allow_nan=False).encode())
    primary = []
    pairs = set()
    pool = None
    for record in attempts:
        _require(record["purpose"] != "control", "CONTROL_HISTORY")
        if record.get("scope") == "field" and not record.get("failure"):
            from spec295_network import verify_network
            verify_network(record)
        _require(record["environment"] == row["id"] and record["group"] == row["group"] and
                 record["split"] == row["split"], "FOREIGN_HISTORY")
        kind = record["purpose"]
        if kind != "primary":
            _require(kind not in pairs, "DUPLICATE_PAIR")
            pairs.add(kind)
        else:
            _require(not pairs, "PRIMARY_AFTER_PAIR")
            primary.append(record)
        receipt = record.get("receipt")
        if receipt is None:
            continue
        _require(receipt["initial_digest"] == initial_digest and
                 receipt["seed_hex"] == spec["seed_hex"] and
                 receipt["batch"] == batch and receipt["check_budget"] == budget and
                 not receipt["replay"], "INITIAL_DRIFT")
        pool = pool or receipt["pool_digest"]
        _require(receipt["pool_digest"] == pool, "POOL_DRIFT")
    if purpose == "primary":
        _require(not pairs and len(primary) < spec["primary_cap"], "PRIMARY_CAP")
    else:
        _require(purpose not in pairs and spec["pair_caps"].get(purpose) == 1 and
                 len(primary) == spec["primary_cap"], "PAIR_CAP")
        # A supplementary draw can close both contrasts with different anchors.
        # A failed execution still consumes its draw.
        change, fixed = (2, 3) if purpose == "change_split" else (3, 2)
        actions = [a["receipt"]["action"] for a in attempts if a.get("receipt")]
        for i, a in enumerate(actions):
            for b in actions[:i]:
                _require(a[:2] != b[:2] or a[change] == b[change] or
                         a[fixed] != b[fixed], "PAIR_ALREADY_PRESENT")
    history = [a["receipt"]["action"] for a in primary if a.get("receipt")]
    options = dict(spec, environment=row["id"], group=row["group"], split=row["split"],
                   initial_digest=initial_digest, history=history, draw=len(history),
                   purpose=purpose, batch=batch, check_budget=budget, prior_attempts=len(primary))
    if pool:
        options["pool_digest"] = pool
    return options


def control_request(row, initial, action):
    """Keep assigned controls outside the train/validation draw history."""
    options = sampling_request(row, initial, [])
    return dict(options, mode="FIXED_CONTROL", split="control", purpose="control",
                control_action=action)


def check_executed_layers(action, execution):
    """Compare native runner layer bounds to the selected cumulative cuts."""
    _, degrees, (cuts, _), owners = action
    _require(len(cuts) == len(degrees) and len(owners) == sum(degrees), "CUTS")
    expected = {}
    first = rank = 0
    for end, width in zip(cuts, degrees):
        _require(end > first and width > 0, "CUTS")
        for provider, _, _ in owners[rank:rank + width]:
            expected[provider] = (first, end)
        rank += width
        first = end
    _require(len(expected) == len(execution) == len(owners) and
             expected == {r["provider"]: tuple(r["layers"]) for r in execution}, "RUNNER_LAYERS")


def _event(lines, event, field):
    matches = [line for line in lines if "NDNSF_DI_" + event + " requestId=" in line]
    _require(len(matches) == 1, event)
    head, wire = matches[0].split(" " + field + "=", 1)
    value, length = json.JSONDecoder().raw_decode(wire)
    return dict(re.findall(r"(\w+)=(\S+)", head)), value, wire[:length]


def verify_turn(log, request, providers, options, *, previous=None, stateless=False):
    """Join the pre-draw snapshot to the committed placement and completed workers."""
    rid = request["requestId"]
    lines = [line for line in log.splitlines() if " requestId=" + rid + " " in line]
    info, snapshot, wire = _event(lines, "SAMPLING_INPUT", "snapshotJson")
    draw, receipt, _ = _event(lines, "SAMPLING_DRAW", "receiptJson")
    bound, roles, _ = _event(lines, "SAMPLING_BOUND", "roles")
    selected, sealed, _ = _event(lines, "NATIVE_PLACEMENT_SELECTED", "providerByRoleJson")
    _require(_digest(wire.encode()) == info["snapshot"] == draw["snapshot"], "SNAPSHOT")
    _require(all(receipt[k] == options[k] for k in (
        "version", "environment", "group", "split", "purpose", "initial_digest", "draw",
        "seed_hex", "order_seed_hex", "check_budget", "batch")), "REQUEST_BINDING")
    _require(receipt["replay"] == (previous is not None), "REPLAY")
    control = options["purpose"] == "control"
    if control:
        _require(options["mode"] == "FIXED_CONTROL" and options["split"] == "control" and
                 receipt["action"] == options["control_action"] and
                 not {"probability", "branch_counts", "anchor"}.intersection(receipt), "CONTROL")
    if previous is not None:
        _require(previous["action"] == receipt["action"], "WARM_REDRAW")
    elif not control:
        counts = receipt["branch_counts"]
        probability = Fraction(*receipt["probability"])
        _require(all(c > 0 for c in counts) and 0 < probability <= 1, "PROBABILITY")
        if options["purpose"] == "primary":
            _require(len(counts) == 4 and probability == Fraction(1, math.prod(counts)),
                     "BRANCH_COUNTS")
        else:
            _require(len(counts) == 2 and receipt["anchor"] in options["history"], "ANCHOR")
        _require(receipt["action"] not in options["history"], "REPEATED_ACTION")
    _require(receipt["checked"] <= receipt["check_budget"] and
             sum(receipt[k] for k in ("unique", "rejected", "incompatible", "duplicates"))
             == receipt["checked"], "INVENTORY")
    _require(request["status"] == "executed" and request["leaseDrainConfirmed"] and
             request["responseStatus"] and not request["error"], "TERMINAL")
    _require(roles == sealed and selected["strategy"] == "native-fixed-provider-map", "SEAL")
    admitted = {o["provider"]: o["boot_epoch"] for o in snapshot["provider_offers"]}
    _require(snapshot["request_id"] == rid and set(admitted) <= set(snapshot["provider_roster"]),
             "FOREIGN_OFFER")
    by_provider = {p: backend for p, backend, device in receipt["action"][3]}
    _require(set(roles.values()) == set(by_provider) <= set(admitted) and
             len(roles) == len(by_provider) == sum(receipt["action"][1]), "ROSTER")
    order = json.loads(bound["order"])
    _require(len(order) == len(roles) and set(order) == set(roles) and
             [roles[k] for k in order] == [p[0] for p in receipt["action"][3]], "ROLE_ORDER")
    completed = [r for r in providers if r["requestId"] == rid]
    _require(len(completed) == len(roles) and
             {r["role"]: r["provider"] for r in completed} == roles, "EXECUTED_MAP")
    for r in completed:
        final = r["finalExecutionEvidence"]
        _require(str(admitted[r["provider"]]) == str(r["providerBootId"]), "RESTART")
        # A stateless CALL_SUBGRAPH bypasses NativeEpochCoordinator. Its final
        # runner evidence must belong to this admitted attempt and sealed plan.
        ran = r["epochsExecuted"] > 0
        if stateless:
            ran = (r.get("hasEpochStatistics") is False and r["epochsExecuted"] == 0 and
                   bool(r.get("sealedComputeEntries")) and final.get("planDigest") == r["planDigest"] and
                   final.get("attemptEpoch") == str(r["attemptEpoch"]) and
                   final.get("loadCompleted") == "true" and final.get("exactForwardCacheHit") == "false")
        _require(r["planDigest"] == request["planDigest"] and r["completionAdmitted"] and
                 not r["failureReason"] and ran and
                 final["providerBootId"] == r["providerBootId"] and r["role"] in final["roles"] and
                 final["providerName"] == r["provider"] and final["requestId"] == rid and
                 final["realCompute"] == final["executionCompleted"] == "true" and
                 final["runnerKind"] == by_provider[r["provider"]] and
                 final["cpuFallbackUsed"] == "false", "EXECUTION")
    # Both timestamps come from the same Requester monotonic clock. Targeted
    # probes have independent request IDs and must never start the label.
    def timestamp(marker):
        times = [int(m[1]) for line in lines if marker in line
                 for m in [re.search(r" steady_us=(\d+)", line)] if m]
        _require(len(times) == 1, "REQUEST_CLOCK")
        return times[0]

    start = timestamp(" role=user event=SELECTION_PUBLISHED ")
    end = timestamp(" executionRole=requester phase=terminal ")
    _require(end > start and end - start <= request["elapsedMs"] * 1000, "CLOCK_ORDER")
    return dict(receipt=receipt, snapshot_digest=info["snapshot"], candidate=bound["candidate"],
                authorized=len(snapshot["provider_roster"]), admitted=len(admitted),
                selection_to_terminal_ms=(end - start) / 1000, selection_us=start, terminal_us=end,
                plan=request["planDigest"], roles=roles, request_id=rid,
                elapsed_ms=request["elapsedMs"])


def check_releases(events, request_id, roles):
    """Check each positive ACK on its owner's clock, including unused Providers."""
    status = {}
    for provider, log in events.items():
        rows = [dict(re.findall(r"(\w+)=(\S+)", line)) for line in log.splitlines()
                if " event=EXCLUSIVE_ACK_" in line and " requestId=" + request_id + " " in line]
        if not rows or rows[0]["event"] != "EXCLUSIVE_ACK_OFFERED":
            _require(provider not in roles.values(), "MISSING_ACK")
            continue
        selected = provider in roles.values()
        result = "SELECTED" if selected else "NOT_SELECTED"
        _require(len(rows) >= 2 and rows[1]["event"] == "EXCLUSIVE_ACK_" + result,
                 "DECISION_MISSING")
        if selected:
            _require(len(rows) == 3 and rows[-1]["event"] == "EXCLUSIVE_ACK_DONE", "LEASE")
        else:
            _require(len(rows) == 2, "UNSELECTED_EXECUTION")
        hold = int(rows[1]["steady_us"]) - int(rows[0]["steady_us"])
        _require(hold >= 0, "PROVIDER_CLOCK")
        status[provider] = dict(result=result, offer_to_decision_ms=hold / 1000)
    _require(set(roles.values()) <= set(status), "MISSING_PROVIDER")
    return status


def attempt_record(options, log, *, attempt_id, parent=None, verified_turns=(),
                   failure=None, censored=False):
    """Retain the first draw even if materialization, this attempt or a warm replay failed."""
    _require(bool(attempt_id) and (bool(verified_turns) or failure) and
             (not censored or failure), "OUTCOME")
    record = {k: options[k] for k in ("environment", "group", "split", "purpose",
                                      "initial_digest", "draw", "batch")}
    record.update(schema="spec295-r14-attempt-v1", attempt_id=attempt_id, parent=parent,
                  failure=failure, censored=censored, receipt=None, turns=list(verified_turns))
    for line in log.splitlines():
        if "NDNSF_DI_SAMPLING_DRAW requestId=" not in line:
            continue
        draw, receipt, _ = _event([line], "SAMPLING_DRAW", "receiptJson")
        if receipt["replay"]:
            _require(record["receipt"] and record["receipt"]["action"] == receipt["action"],
                     "UNBOUND_REPLAY")
            continue
        _require(record["receipt"] is None, "MULTIPLE_DRAWS")
        _require(all(receipt[k] == options[k] for k in ("environment", "group", "split",
                 "initial_digest", "seed_hex", "purpose", "draw", "batch", "check_budget")),
                 "ATTEMPT_BINDING")
        record.update(receipt=receipt, action_digest=_digest(json.dumps(receipt["action"],
                      separators=(",", ":")).encode()), request_id=draw["requestId"],
                      snapshot_digest=draw["snapshot"])
    if verified_turns:
        first = verified_turns[0]
        _require(record["receipt"] == first["receipt"] and
                 record["request_id"] == first["request_id"] and
                 record["snapshot_digest"] == first["snapshot_digest"], "FIRST_DRAW")
    return record
