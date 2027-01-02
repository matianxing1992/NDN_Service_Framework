"""Export the Spec 295 network archive without treating repeated deployments as new traffic."""

import argparse
import csv
import gzip
import json
import math
from pathlib import Path
import sys

from spec295_network import digest, direction_rows, verify_network


def _encode(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":")) if value else ""


def _sites(graph, key):
    return _encode({name: site.get(key) for name, site in graph["sites"].items()})


def _links(graph):
    for key, site in graph["sites"].items():
        edges = site.get("egress") or [e["target"] for e in site.get("directions", [])]
        pairs = [f"{e['from']}>{e['to']}={e['mbps']}/{e['delay_us']}" for e in edges]
        yield key + " " + (",".join(pairs) or "UNKNOWN")


def _downloads(graph, turn, rid):
    transfers = graph.get("shared_transfers", {}).get(rid)
    if transfers is not None:
        return {p: sum(r["verified_bytes"] for r in stages.values())
                for p, stages in transfers.items() if stages}
    if isinstance(turn.get("roles"), list):
        totals = {}
        for role in turn["roles"]:
            if "verifiedBytes" in role:
                provider = role["provider"]
                totals[provider] = totals.get(provider, 0) + role["verifiedBytes"]
        return totals


def _shared_acquisitions(graph, rid):
    """Include verification and staging in the shared-source acquisition interval."""
    result = {}
    for provider, stages in graph.get("shared_transfers", {}).get(rid, {}).items():
        for role, stage in stages.items():
            size = stage["verified_bytes"]
            elapsed = stage.get("acquisition_us")
            if size > 0 and elapsed and elapsed > 0:
                result.setdefault(provider, {})[role] = dict(
                    verified_bytes=size, acquisition_us=elapsed, acquisition_mbps=8 * size / elapsed)
    return result


def _video_result(record):
    """Only the first decision for the sampled component supplies placement features."""
    video, turns, focus = record["video"], record["turns"], record["focus"]
    steps = video["steps"]
    if not (isinstance(steps, int) and steps > 0 and 2 * steps + 3 == len(turns)):
        raise ValueError("incomplete video")
    expected = [("umt5", "text/positive"), ("umt5", "text/negative")]
    expected.extend(("dit", f"denoise/{i}/{branch}")
                    for i in range(steps) for branch in ("positive", "negative"))
    expected.append(("vae", "decode"))
    first, children = {}, {}
    for turn, (part, phase) in zip(turns, expected):
        receipt, rid = turn["receipt"], turn["request_id"]
        fresh = part not in first
        if (rid in children or turn["phase"] != phase or turn["component"] != part or
                receipt["replay"] != (not fresh) or
                receipt["purpose"] != (record["purpose"] if part == focus else "control") or
                ("probability" in receipt) != (fresh and part == focus) or
                receipt["action"][2] != receipt["prepared_candidate"] or
                first.setdefault(part, turn)["receipt"]["action"] != receipt["action"] or
                not (math.isfinite(turn["elapsed_ms"]) and turn["elapsed_ms"] > 0)):
            raise ValueError("inconsistent video child")
        children[rid] = dict(phase=phase, elapsed_ms=turn["elapsed_ms"],
                             execution=turn.get("execution"), action=receipt["action"])
    if (not video.get("generationId") or video["generationId"] in children or
            focus not in first or first[focus]["request_id"] != record["request_id"] or
            first[focus]["receipt"] != record["receipt"] or
            not math.isfinite(video["elapsedMs"]) or
            video["elapsedMs"] < math.fsum(t["elapsed_ms"] for t in turns)):
        raise ValueError("inconsistent video decision or duration")
    return dict(first[focus], elapsed_ms=video["elapsedMs"], execution=children)


def _results(record, graph, common):
    gateway = graph.get("gateway") or {}
    traffic = gateway.get("endpoints", {}).get("local", {}).get("delta") or {}
    rows = (record.get("turns") or record.get("requests") or
            record.get("measurement", {}).get("turns") or [])
    if "video" in record:
        rows = [_video_result(record)]
    elif any("component" in t and "prepared_candidate" in t.get("receipt", {}) for t in rows):
        raise ValueError("missing video parent")
    failures = {k: owner["failure"] for k, owner in record.get("owners", {}).items()
                if owner.get("failure")}
    for i, turn in enumerate(rows or [{}], 1):
        rid = turn.get("request_id") or turn.get("requestId")
        inputs = turn.get("network_inputs") or {}
        action = turn.get("receipt", {}).get("action")
        repo = {p: path["observations"] + path.get("history", [])
                for p, path in inputs.get("repo_paths", {}).items()}
        for obs in record.get("observations") or []:
            if rid and obs["request_id"] == rid:
                for row in obs.get("repoPathRows", []):
                    repo.setdefault(row["reported_by"], []).append(row)
        samples = inputs.get("requester_samples", [])
        yield dict(
            **common, environment=record.get("environment", record.get("scenario_id")),
            scope=record["scope"], purpose=record.get("purpose"), turn=i if rows else "",
            request=record.get("video", {}).get("generationId", rid), decision_request=rid,
            focus=record.get("focus"), mode=action[0] if action else record.get("layout"),
            assignment=_encode(action or turn.get("roles")), execution=_encode(turn.get("execution")),
            model=(record.get("initial") or {}).get("model"),
            workload=_encode((record.get("initial") or {}).get("workload")),
            elapsed_ms=turn.get("elapsed_ms", turn.get("elapsedMs", turn.get("wall_ms"))),
            status=turn.get("status", record.get("status") or
                            ("VERIFIED" if inputs and not record.get("failure") else None)),
            failure=turn.get("error") or record.get("failure") or _encode(failures),
            owner_execution=_encode({k: v.get("execution") for k, v in record.get("owners", {}).items()}),
            directed_links_mbps_delay_us=" | ".join(_links(graph)),
            deployment_gateway_rx_bytes=traffic.get("rx_bytes"),
            deployment_gateway_tx_bytes=traffic.get("tx_bytes"),
            gateway_transport=record.get("network_transport_context") or gateway.get("transport"),
            physical_path=gateway.get("physical_path", "UNKNOWN" if len(graph["sites"]) > 1 else ""),
            ack_rtt_ms=_encode({a["provider"]: (a["sample"] or {}).get("rtt_ms") for a in samples}),
            path_missing=_encode([p for p in inputs.get("paths", []) if p["missing"]]),
            repo_history_status=_encode({p: path.get("history_status", "NOT_REPORTED")
                                         for p, path in inputs.get("repo_paths", {}).items()}),
            repo_missing=_encode({p: path["missing"] for p, path in inputs.get("repo_paths", {}).items()}),
            planned_network=_encode((record.get("initial") or {}).get("network")),
            repo_observations=_encode(repo), verified_download_bytes=_encode(_downloads(graph, turn, rid)),
            shared_acquisition=_encode(_shared_acquisitions(graph, rid)),
            native_bundle_delivery=_encode(graph.get("native_bundle_delivery", {}).get(rid)),
            native_bundle_plaintext_bytes=_encode(graph.get("native_bundle_bytes", {}).get(rid)),
            participants=_sites(graph, "actors"), hosts=_sites(graph, "nodes"),
            provider_resources=_encode(inputs.get("resources")), boots=_sites(graph, "boot_id"),
            topology_digests=_sites(graph, "topology_digest"))


def _mbps(value):
    return value / 125000 if value else None


def _paths(record, graph, common):
    sites = graph["sites"]

    def setting(name, key):
        rows = sites.get(name, {}).get("directions", [])
        return "|".join(map(str, sorted({e["target"][key] for e in rows})))

    peers = {p["site"] for p in (record.get("initial") or {}).get("providers", [])
             if p.get("site") and p["site"] != "LOCAL"}
    for i, turn in enumerate(record["turns"], 1):
        inputs = turn["network_inputs"]
        # Each entry in the sealed snapshot retains its original probe direction.
        offers = inputs["offers"]
        observations = {}
        seen_digests = set()
        for sample in inputs["observations"]:
            row = sample["row"]
            kind = row["kind"]
            if kind not in ("ACTIVE_PROBE_RTT", "ACTIVE_PROBE_GOODPUT"):
                continue
            src, dst = row["src_peer"], row["dst_peer"]
            reporter = src if kind == "ACTIVE_PROBE_RTT" else dst
            key = src, dst, kind
            direction = ("REQUESTER_RESPONDER_ROUND_TRIP" if kind == "ACTIVE_PROBE_RTT"
                         else "PAYLOAD_SOURCE_TO_RECEIVER")
            if (key in observations or not row.get("source_digest") or
                    row["source_digest"] in seen_digests or row.get("direction_semantics") != direction or
                    src == dst or sample["reported_by"] != reporter or
                    not row["captured_at_ms"] <= inputs["captured_at_ms"] < row["expires_at_ms"] or
                    any(peer not in offers or str(offers[peer]["boot"]) != str(row[side + "_boot_epoch"])
                        for side, peer in (("src", src), ("dst", dst)))):
                raise ValueError("invalid or repeated peer observation")
            seen_digests.add(row["source_digest"])
            observations[key] = row
        action = turn["receipt"]["action"]
        candidate = turn["receipt"].get("prepared_candidate")
        if candidate:
            if action[2] != candidate:
                raise ValueError("inconsistent prepared candidate")
            ends, weights = [], []
        else:
            ends, weights = action[2]
        counts = [end - start for start, end in zip([0] + ends, ends)]
        directions = [(s, d) for s in offers for d in offers if s != d]
        if not directions:
            src, = offers
            directions = [(src, None)]
        for src, dst in directions:
            # For Data S -> D, D sends the Interest and measures the round trip to S.
            rtt = observations.get((dst, src, "ACTIVE_PROBE_RTT"), {})
            train = observations.get((src, dst, "ACTIVE_PROBE_GOODPUT"), {})
            missing = "MISSING" if dst else "NOT_APPLICABLE"
            status = train.get("probe_rate_status", missing)
            rate = train.get("probe_train_goodput_mbps")
            if status in ("MEASURED_GOODPUT", "CONSERVATIVE_BOUND") and not (rate and rate > 0):
                raise ValueError("invalid peer rate")
            delay = rtt.get("rtt_ms")
            resources = inputs["resources"][src] or {}
            limits = resources.get("limits", {})
            nic = resources.get("network_interface") or {}
            devices = inputs["offers"][src].get("devices") or []
            yield dict(
                **common, environment=record["environment"], purpose=record["purpose"],
                phase=turn.get("phase"), prepared_candidate=candidate,
                turn=i, request=turn["request_id"], mode=action[0], end_layers="/".join(map(str, ends)),
                layer_counts="/".join(map(str, counts)), stage_degrees="/".join(map(str, action[1])),
                tp_splits=_encode(weights), ordered_placement=",".join(p[0]+" "+p[1] for p in action[3]),
                gateway_host="|".join(sorted(peers)) if graph.get("gateway") else "",
                local_topology=sites.get("local", {}).get("topology_digest"),
                peer_topology=sites.get("peer", {}).get("topology_digest"),
                local_directions=len(sites.get("local", {}).get("directions", [])),
                peer_directions=len(sites.get("peer", {}).get("directions", [])),
                local_delay_us=setting("local", "delay_us"), peer_delay_us=setting("peer", "delay_us"),
                local_limit_mbps=setting("local", "mbps"), peer_limit_mbps=setting("peer", "mbps"),
                physical_capacity_mbps="UNKNOWN" if graph.get("gateway") else "",
                requester_elapsed_ms=turn["elapsed_ms"],
                selection_to_terminal_ms=turn["selection_to_terminal_ms"],
                src=src, dst=dst, rtt_initiator=dst,
                rtt_ms=delay if delay and delay > 0 else None,
                rtt_status=("MEASURED" if delay and delay > 0 else "UNKNOWN") if rtt else missing,
                rtt_digest=rtt.get("source_digest"), train_digest=train.get("source_digest"),
                rtt_age_ms=inputs["captured_at_ms"] - rtt["captured_at_ms"] if rtt else None,
                train_age_ms=inputs["captured_at_ms"] - train["captured_at_ms"] if train else None,
                data_mbps=rate if status == "MEASURED_GOODPUT" else None,
                bound_mbps=rate if status == "CONSERVATIVE_BOUND" else None,
                rate_status=status, reason=train.get("probe_rate_reason"),
                source_nic_limit_mbps=_mbps(limits.get("nic_bytes_per_second")),
                source_nic_link_mbps=_mbps(nic.get("link_bytes_per_second")),
                source_cpu_millicores=limits.get("cpu_millicores"),
                source_memory_limit_bytes=limits.get("host_memory_bytes"),
                source_gpu_free_MiB="|".join(str(d["free_memory_mb"]) for d in devices),
                source_disk_limit_bytes=limits.get("disk_bytes"), snapshot=turn["snapshot_digest"])


def _observations(record, graph, common):
    """One row per pre-selection sample, or an explicit gap for each unobserved path."""
    sites = {a["identity"]: name for name, site in graph["sites"].items() for a in site["actors"]}
    requester, = [a["identity"] for site in graph["sites"].values()
                  for a in site["actors"] if a["kind"] == "requester"]
    for i, turn in enumerate(record["turns"], 1):
        inputs = turn["network_inputs"]
        decision = inputs["captured_at_ms"]
        base = dict(**common, environment=record.get("environment"), turn=i,
                    request=turn["request_id"], snapshot=turn["snapshot_digest"],
                    snapshot_ms=decision)
        expected = {(requester, p, "ACK_RTT") for p in inputs["offers"]}
        for path in inputs["paths"]:
            for kind in ("ACTIVE_PROBE_RTT", "ACTIVE_PROBE_GOODPUT"):
                expected.add((path["src"], path["dst"], kind))
        samples = list(inputs["observations"])
        for p, path in inputs.get("repo_paths", {}).items():
            repo = path["repo"]
            expected.update([(p, repo, "ACTIVE_PROBE_RTT"), (repo, p, "ACTIVE_PROBE_GOODPUT"),
                             (repo, p, "DATA_FETCH")])
            samples.extend(path["observations"])
            samples.extend(path.get("history", []))
        for sample in inputs["requester_samples"]:
            row = sample["sample"]
            if row:
                samples.append(dict(source_kind="ACK", reported_by=requester,
                                    row=dict(row, src_peer=requester, dst_peer=sample["provider"],
                                             captured_at_ms=row["observed_at_ms"])))

        def observation(src, dst, kind, item):
            row = item.get("row", {})
            seen = row.get("captured_at_ms")
            expiry = row.get("expires_at_ms")
            status = row.get("probe_rate_status") or ("OBSERVED" if item else "MISSING")
            return dict(**base, src=src, dst=dst, src_site=sites[src], dst_site=sites[dst],
                        kind=kind, direction=row.get("direction_semantics") or
                        ("REQUESTER_RESPONDER_ROUND_TRIP" if kind.endswith("RTT")
                         else "PAYLOAD_SOURCE_TO_RECEIVER"),
                        reporter=item.get("reported_by"), source=item.get("source_kind"),
                        captured_ms=seen, age_ms=decision-seen if seen is not None else None,
                        expires_ms=expiry, status=status, reason=row.get("probe_rate_reason"),
                        rtt_ms=row.get("rtt_ms"), train_mbps=row.get("probe_train_goodput_mbps")
                        if status in ("MEASURED_GOODPUT", "CONSERVATIVE_BOUND") else None,
                        prior_fetch_mbps=row.get("goodput_mbps") if kind == "DATA_FETCH" else None,
                        source_digest=row.get("source_digest"))

        for item in samples:
            row = item["row"]
            key = row["src_peer"], row["dst_peer"], row["kind"]
            if item["source_kind"] != "ACK_HISTORY":
                expected.discard(key)
            yield observation(*key, item)
        for key in sorted(expected):
            yield observation(*key, {})


def _benchmarks(record, common):
    for i, turn in enumerate(record["turns"], 1):
        inputs = turn["network_inputs"]
        now = inputs["captured_at_ms"]
        selected = {r[0]: r[2] for r in turn["receipt"]["action"][3]}
        for provider, offer in inputs["offers"].items():
            rows = {r["device"]: r for r in offer.get("compute_benchmark_v1", [])}
            devices = [d["device"] for d in (offer.get("devices") or [])]
            for device in sorted(set(devices + list(rows)) or {selected.get(provider, "cpu")}):
                score = rows.get(device, {})
                age = now - score["measured_at_ms"] if score else None
                reason = ("NOT_REPORTED" if not score else
                          "FUTURE" if age < 0 else
                          "EXPIRED" if now >= min(score["expires_at_ms"], offer["expires_at_ms"])
                          else "")
                yield dict(**common, environment=record["environment"], split=record["split"],
                           turn=i, request=turn["request_id"], snapshot=turn["snapshot_digest"],
                           snapshot_ms=now, provider=provider, boot=offer["boot"],
                           offer_digest=offer["digest"], device=device,
                           selected=selected.get(provider) == device,
                           source="UNKNOWN" if reason else "ACK_MEASURED", reason=reason,
                           age_ms=age, score_ms=None if reason else score["score_ms"],
                           parts_ms="" if reason else _encode(score["parts_ms"]),
                           **{key: score.get(key) for key in ("suite_digest", "measurement_id",
                              "config_digest", "measured_at_ms", "expires_at_ms", "backend",
                              "threads", "cpu_millicores")})


def _followups(graph, common):
    for rid, event in graph.get("sampling_followups", {}).items():
        by_edge = {}
        for sample in event["observations"]:
            row = sample["row"]
            edge = row["src_peer"], row["dst_peer"]
            if row["kind"] == "ACTIVE_PROBE_RTT":
                edge = edge[::-1]
            by_edge.setdefault(edge, []).append(sample)
        for path in event["paths"]:
            edge = path["src"], path["dst"]
            yield dict(**common, request_id=rid, snapshot=event["snapshot"], plan=event["plan"],
                       prior_rounds=event["prior_rounds"], round_status=event["status"],
                       started_at_ms=event.get("started_at_ms"), finished_at_ms=event["finished_at_ms"],
                       **path, samples=_encode(by_edge.get(edge, [])))


def partition_rows(rows, families=None):
    """Join text groups sharing any input, keeping later splits out of earlier cohorts."""
    priority = ("train", "val", "test")
    splits, by_input, by_group = {}, {}, {}
    for row in rows:
        group, split = row["group"], row["split"]
        if not group or split not in priority or splits.setdefault(group, split) != split:
            raise ValueError("invalid or conflicting group split")
        if not row["inputs"]:
            raise ValueError("missing text input identity")
        keys = set(row["inputs"])
        if families:
            keys.update(("family", families[key]) for key in row["inputs"] if key in families)
        for key in keys:
            by_input.setdefault(key, set()).add(group)
            by_group.setdefault(group, set()).add(key)

    units = {}
    for start in sorted(splits):
        if start in units:
            continue
        todo, members = {start}, set()
        while todo:
            group = todo.pop()
            members.add(group)
            for key in by_group[group]:
                todo.update(by_input.pop(key, set()) - members)
        first = min((splits[g] for g in members), key=priority.index)
        for group in members:
            units[group] = (start, first)
    for row in rows:
        unit, first = units[row["group"]]
        yield dict(row, inputs=_encode(row["inputs"]), unit=unit,
                   eligible_split=first if row["split"] == first else None)


def export_rows(entries, *, intervals=False, paths=False, observations=False, benchmarks=False,
                followups=False, partitions=False, families=None):
    seen = set()
    cohort = []
    for entry in entries:
        idx, record = entry["index"], entry["record"]
        key = record["attempt_id"]
        if (key in seen or key != idx["attempt"] or record["scope"] != idx["scope"] or
                digest(record) != idx["sha256"] or record.get("network_digest") != idx["network_digest"]
                or bool(idx.get("diagnostic_only")) != ("network" not in record)):
            raise ValueError("inconsistent network index for " + key)
        seen.add(key)
        graph = record.get("network", record)
        if "network" in record:
            verify_network(record)
        common = dict(attempt=key, evidence=idx["path"], record_digest=idx["sha256"],
                      network_evidence=idx["network_digest"], missing_evidence=_encode(idx["missing"]),
                      diagnostic_only=bool(idx.get("diagnostic_only")))
        if partitions:
            if record["scope"] != "field" or record.get("video") or "network" not in record:
                continue
            initial = record["initial"]
            inputs = initial.get("inputs")
            if (digest(initial) != record["initial_digest"] or not isinstance(inputs, list)
                    or not all(isinstance(v, str) and v for v in inputs)):
                raise ValueError("invalid text input binding for " + key)
            cohort.append(dict(**common, group=record["group"], split=record["split"],
                               environment=record["environment"], purpose=record["purpose"],
                               failed=bool(record.get("failure") or record.get("censored")),
                               inputs=inputs))
        elif intervals:
            for name, site in graph["sites"].items():
                if not site.get("missing"):
                    for row in direction_rows(site):
                        yield dict(**common, site=name, **row)
        elif followups:
            yield from _followups(graph, common)
        elif benchmarks:
            if "network" in record:
                yield from _benchmarks(record, common)
        elif observations:
            if "network" in record:
                yield from _observations(record, graph, common)
        elif paths:
            if "network" in record:
                yield from _paths(record, graph, common)
        else:
            yield from _results(record, graph, common)
    if partitions:
        yield from partition_rows(cohort, families)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="network-evidence.jsonl.gz")
    view = parser.add_mutually_exclusive_group()
    view.add_argument("--paths", action="store_true", help="one row per Data direction with receiver-initiated RTT")
    view.add_argument("--observations", action="store_true", help="individual samples and missing paths")
    view.add_argument("--intervals", action="store_true", help="one row per directed tc interval")
    view.add_argument("--benchmarks", action="store_true", help="per-offer compute measurements")
    view.add_argument("--followups", action="store_true", help="post-draw dependency measurements")
    view.add_argument("--partitions", action="store_true", help="audit text field input overlap across splits")
    parser.add_argument("--input-families", type=Path, help="JSON mapping input hashes to shared sources")
    args = parser.parse_args()
    families = None
    if args.input_families:
        families = json.loads(args.input_families.read_bytes())
        if (not args.partitions or not isinstance(families, dict)
                or not all(isinstance(v, str) and v for v in families.values())):
            parser.error("--input-families requires --partitions and a hash-to-family mapping")
    with gzip.open(args.archive) as stream:
        writer = None
        for row in export_rows(map(json.loads, stream), intervals=args.intervals, paths=args.paths,
                               observations=args.observations, benchmarks=args.benchmarks,
                               followups=args.followups, partitions=args.partitions, families=families):
            if writer is None:
                writer = csv.DictWriter(sys.stdout, fieldnames=list(row))
                writer.writeheader()
            writer.writerow(row)
