"""Preserve the network ground truth separately from decision-time measurements."""

import hashlib
import json
import math
import re
import xml.etree.ElementTree as ET


def _check(condition, label):
    if not condition:
        raise ValueError("SPEC295_NETWORK_" + label)


def digest(value):
    wire = json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()
    return "sha256:" + hashlib.sha256(wire).hexdigest()


def _key(target):
    return target["from"], target["to"]


def _interfaces(rows, expected, links, phase, nodes):
    result = {}
    devices = set()
    for row in rows:
        key = _key(row["target"])
        source = key[0]
        route = row["route"]
        device = (source, row["dev"])
        _check(key in expected and key not in result and device not in devices
               and expected[key] == row["target"] and row["source"] == nodes[source]["id"]
               and route["dev"] == row["dev"] and row["peer"] == route["dst"]
               and (route["prefsrc"], row["peer"]) == links[key], "INTERFACE")
        devices.add(device)
        roots = [q for q in row["qdiscs"] if q.get("root") and q["kind"] == "netem"
                 and q["handle"] == "7:"]
        _check(len(roots) == 1, "QDISC")
        q = roots[0]
        opts = q["options"]
        plan = expected[key]
        rate = plan.get("next_mbps", plan["mbps"]) if phase in ("switch", "final") else plan["mbps"]
        delay = opts.get("delay", {})
        # iproute2 converts seconds to ticks and can print 49 us for a 50 us target.
        _check(opts["rate"]["rate"] == rate * 125000 and opts["limit"] == plan["queue_packets"]
               and abs(delay.get("delay", 0) * 1e6 - plan["delay_us"]) <= 1.001
               and abs(delay.get("jitter", 0) * 1e6 - plan.get("jitter_us", 0)) <= 1.001
               and abs(opts.get("loss-random", {}).get("loss", 0) * 100 -
                       plan.get("loss_percent", 0)) <= 0.00005,
               "SHAPING")
        result[key] = dict(dev=row["dev"], observed_ns=row["observed_ns"], options=opts,
                           **{k: q[k] for k in ("bytes", "packets", "drops", "overlimits",
                                                "requeues", "backlog", "qlen")})
    _check(result.keys() == expected.keys(), "MISSING_DIRECTION")
    return result


def _actors(config):
    return [{**{k: actor[k] for k in ("identity", "kind", "node", "resources")},
             "limits": {k: v for k, v in actor["parameters"].items() if k.startswith("limit-")}}
            for actor in config["actors"] if not actor["external"]]


def site_record(folder, topology, *, boot, config_digest):
    """Read the installed manager's normalized configuration and both sets of counters."""
    def read(name):
        return json.loads((folder / (name + ".json")).read_text())

    op = read("operation")
    config = read("configuration")
    platform = config["platform"]
    # cluster.up includes the per-transfer arguments in a Repo benchmark's identity.
    identity = config
    if op.get("operation") == "repo-benchmark":
        identity = dict(config, repo_benchmark=op["repo_benchmark"])
    _check(op["boot_id"] == boot and op["deployment_id"] == config["deployment_id"]
           and "sha256:" + op["configuration_sha256"] == digest(identity) == config_digest
           and platform["kind"] == "minindn", "SITE")
    wire = topology.read_bytes()
    _check("sha256:" + hashlib.sha256(wire).hexdigest() == platform["topology_sha256"], "TOPOLOGY")
    nodes = {node["host"]: {k: node[k] for k in ("id", "cpus", "gpu_devices")}
             for node in config["nodes"]}
    actors = _actors(config)
    routes = read("routes")["commands"]
    _check(routes and all(cmd["exit_code"] == 0 for cmd in routes), "ROUTES")
    before, after = read("forwarding-before"), read("forwarding-after")
    expected = {_key(row): row for row in platform["egress"]}
    _check(expected and len(expected) == len(platform["egress"]), "EGRESS")
    links = {}
    hosts = {node["id"]: host for host, node in nodes.items()}
    for frame in (before, after):
        _check(hosts.keys() == frame.keys(), "NFD_ROSTER")
        edges = {}
        for node_id, info in frame.items():
            host = hosts[node_id]
            _check(host == info["host"] and info["cs"] and info["face"] and info["fib"], "NFD")
            for link in info["links"]:
                key = host, link["peer"]
                _check(key not in edges, "DUPLICATE_LINK")
                edges[key] = link["ip"], link["peer_ip"]
        _check(edges.keys() == expected.keys() and (not links or links == edges)
               and all(edges.get((b, a)) == addr[::-1] for (a, b), addr in edges.items()), "GRAPH")
        links = edges
    phases = ["initial", "final"]
    if any("next_mbps" in row for row in expected.values()):
        phases[1:1] = ["before-switch", "switch"]
    samples = {phase: _interfaces(read("egress-" + phase)["interfaces"], expected, links, phase, nodes)
               for phase in phases}
    directions = []
    for key, target in expected.items():
        observations = {phase: samples[phase][key] for phase in phases}
        intervals = []
        for left, right in zip(phases, phases[1:]):
            start, end = observations[left], observations[right]
            _check(start["dev"] == end["dev"] and end["observed_ns"] > start["observed_ns"],
                   "INTERVAL")
            if right == "switch" and "next_mbps" in target:
                continue  # Replacing a qdisc resets its cumulative counters.
            delta = {k: end[k] - start[k] for k in ("bytes", "packets", "drops",
                                                      "overlimits", "requeues")}
            _check(min(delta.values()) >= 0, "COUNTER_RESET")
            intervals.append(dict(start=left, end=right, **delta))
        directions.append(dict(target=target, interfaces=links[key], observations=observations,
                               intervals=intervals))
    return dict(boot_id=boot, deployment_id=config["deployment_id"], config_digest=config_digest,
                topology=wire.decode(), topology_digest=platform["topology_sha256"], nodes=nodes,
                actors=actors, routes=routes, forwarding=dict(before=before, after=after),
                directions=directions)


def direction_rows(site):
    """Flatten a verified site without combining opposite directions or counter epochs."""
    for edge in site["directions"]:
        target = edge["target"]
        for interval in edge["intervals"]:
            before = edge["observations"][interval["start"]]
            after = edge["observations"][interval["end"]]
            opts = before["options"]
            delay = opts.get("delay", {})
            switched = interval["start"] == "switch"
            yield dict(
                boot=site["boot_id"], topology_digest=site["topology_digest"],
                src=target["from"], dst=target["to"], device=before["dev"],
                src_address=edge["interfaces"][0], dst_address=edge["interfaces"][1],
                start_ns=before["observed_ns"], end_ns=after["observed_ns"],
                target_mbps=target.get("next_mbps", target["mbps"]) if switched else target["mbps"],
                target_delay_us=target["delay_us"], target_jitter_us=target.get("jitter_us", 0),
                target_loss_pct=target.get("loss_percent", 0),
                tc_mbps=opts["rate"]["rate"] / 125000, tc_limit_packets=opts["limit"],
                tc_delay_us=delay.get("delay", 0) * 1e6, tc_jitter_us=delay.get("jitter", 0) * 1e6,
                tc_loss_pct=opts.get("loss-random", {}).get("loss", 0) * 100,
                qlen_start=before["qlen"], qlen_end=after["qlen"],
                backlog_start=before["backlog"], backlog_end=after["backlog"], **interval)


def _repo_paths(snap, offers, repo):
    """Keep short trains and previous verified transfers distinct from this run's outcomes."""
    rows = snap.get("repo_path_observations", [])
    history = {p: o["values"]["repo_probe_v1"] for p, o in offers.items()
               if "repo_probe_v1" in o.get("values", {})}
    _check(repo or not (rows or history), "REPO_OWNER")
    if not repo:
        return {}
    result = {p: dict(repo=repo, provider=p, observations=[], missing=[])
              for p in offers}
    available = set()
    boot = None
    for item in rows:
        provider, row = item["reported_by"], item["row"]
        rtt = row["kind"] == "ACTIVE_PROBE_RTT"
        sender, receiver = ("src", "dst") if rtt else ("dst", "src")
        epoch = row[receiver + "_boot_epoch"]
        _check(provider in offers and item["source_kind"] == "TARGETED_RESPONSE" and
               row[sender + "_peer"] == provider and row[receiver + "_peer"] == repo and
               str(row[sender + "_boot_epoch"]) == str(offers[provider]["boot_epoch"]) and
               epoch and (boot is None or boot == epoch) and
               row["captured_at_ms"] <= snap["captured_at_ms"] < row["expires_at_ms"],
               "REPO_PATH")
        boot = epoch
        result[provider]["observations"].append(item)
        if rtt:
            if (row["rtt_ms"] or 0) > 0:
                available.add((provider, "rtt"))
        elif row["kind"] == "ACTIVE_PROBE_GOODPUT":
            if (row["probe_rate_status"] in ("MEASURED_GOODPUT", "CONSERVATIVE_BOUND")
                    and (row["probe_train_goodput_mbps"] or 0) > 0):
                available.add((provider, "train"))
        else:
            _check(row["kind"] == "DATA_FETCH" and row["goodput_mbps"] > 0 and
                   row["encoded_bytes"] > row["tail_bytes"] > 0, "REPO_READ")
            available.add((provider, "prior_read"))
    for p, pair in history.items():
        _check(isinstance(pair, list) and len(pair) == 2, "REPO_ACK_SHAPE")
        rtt, train = pair
        epoch = rtt["dst_boot_epoch"]
        now = snap["captured_at_ms"]
        _check(rtt["kind"] == "ACTIVE_PROBE_RTT" and train["kind"] == "ACTIVE_PROBE_GOODPUT"
               and (rtt["src_peer"], rtt["dst_peer"]) == (p, repo)
               and (train["src_peer"], train["dst_peer"]) == (repo, p)
               and epoch and epoch == train["src_boot_epoch"]
               and rtt["src_boot_epoch"] == train["dst_boot_epoch"] == offers[p]["boot_epoch"]
               and train["probe_segments_sent"] == 4 and train["probe_signature_valid"]
               and all(row["observer_peer"] == p and row["observer_boot_epoch"] == offers[p]["boot_epoch"]
                       and 0 < row["captured_at_ms"] <= now
                       and 0 < row["expires_at_ms"] - row["captured_at_ms"] <= 5000
                       for row in pair), "REPO_ACK_BINDING")
        status = ("EXPIRED" if any(row["expires_at_ms"] <= now for row in pair) else
                  "BOOT_CHANGED" if boot is not None and epoch != boot else
                  "BOOT_CONFIRMED" if boot is not None else "BOOT_UNCONFIRMED")
        result[p]["history_status"] = status
        if status not in ("EXPIRED", "BOOT_CHANGED"):
            result[p]["history"] = [dict(source_kind="ACK_HISTORY", reported_by=p, row=row)
                                    for row in pair]
    for p, path in result.items():
        path["missing"] = [k for k in ("rtt", "train", "prior_read") if (p, k) not in available]
    return dict(repo_paths=result)


def shared_transfers(log, request, roles):
    """Check per-role verified ciphertext against the Provider admission event."""
    records = {}
    pending = {}
    for line in log.splitlines():
        if "NDNSF_DI_SHARED_MODEL_" not in line:
            continue
        fields = dict(re.findall(r"(\w+)=([^ ]+)", line))
        if fields.get("session", fields.get("requestId")) != request:
            continue
        if "NDNSF_DI_SHARED_MODEL_VERIFIED " in line:
            key = fields["digest"]
            _check(key not in pending, "REPO_DUPLICATE")
            pending[key] = int(fields["bytes"])
        elif "NDNSF_DI_SHARED_MODEL_READY " in line:
            role = fields["role"]
            count = int(fields["verifiedBytes"])
            _check(role in roles and role not in records and sum(pending.values()) == count,
                   "REPO_BYTES")
            records[role] = dict(verified_bytes=count, acquisition_us=int(fields["acquisitionUs"]),
                                 objects=pending)
            pending = {}
    _check(not pending and records.keys() == set(roles), "REPO_ROLES")
    return records


def native_bundle_bytes(log, turn, provider):
    """Count decrypted material bundles once. Unpacked slices share their bytes."""
    return _native_bundles(log, turn, provider, None)[0]


def native_bundle_delivery(log, turn, provider, repo):
    """Post-execution encoded transfer rate, including retries and excluding assembly."""
    return _native_bundles(log, turn, provider, repo)[1]


def _native_bundles(log, turn, provider, repo):
    roles = {role for role, actor in turn["roles"].items() if actor == provider}
    hits = set()
    objects = {}
    epochs = set()
    active = {}
    deliveries = {}
    for line in log.splitlines():
        if active and "NDNSF_NETWORK_TELEMETRY event=large_data_fetch " in line:
            sample = dict(re.findall(r"(\w+)=([^ ]+)", line))
            name = sample.get("dataName")
            if name in active:
                deliveries[active[name]].append(sample)
            continue
        fetch = "NDNSF_DI_PROVIDER_MATERIAL_FETCH " in line and " kind=material-bundle " in line
        if not fetch and "NDNSF_DI_PROVIDER_PREPARATION phase=RUNNER_REUSE_HIT " not in line:
            continue
        row = dict(re.findall(r"(\w+)=([^ ]+)", line))
        if row.get("requestId") != turn["request_id"]:
            continue
        role = row["role"]
        _check(role in roles and row["provider"] == provider and row["planDigest"] == turn["plan"],
               "REPO_BINDING")
        epochs.add(row["attemptEpoch"])
        if not fetch:
            hits.add(role)
            continue
        name = row["name"]
        key = role, name
        parts = objects.setdefault(key, [])
        _check(len(parts) < 3 and row["status"] == ("begin", "returned", "verified")[len(parts)],
               "REPO_SEQUENCE")
        if parts:
            _check(row["digest"] == row["expectedDigest"] == parts[0]["expectedDigest"]
                   and int(row["bytes"]) > 0, "REPO_DIGEST")
        if repo and row["status"] == "begin":
            active[name] = key
            deliveries[key] = []
        elif row["status"] == "returned":
            active.pop(name, None)
        parts.append(row)
    fetched = {role for role, _ in objects}
    _check(len(epochs) <= 1 and not hits & fetched, "REPO_CONFLICT")
    _check(all(len(parts) == 3 and parts[1]["bytes"] == parts[2]["bytes"]
               for parts in objects.values()), "REPO_BYTES")
    if not roles or hits | fetched != roles:
        return None, None
    plain = sum(int(parts[2]["bytes"]) for parts in objects.values())
    # The telemetry event precedes decryption. Count only complete, verified
    # bundles and never turn a cache hit or a partial trace into a rate.
    if not deliveries or any(len(samples) != 1 for samples in deliveries.values()):
        return plain, None
    size = timeouts = nacks = 0
    elapsed = 0.0
    for (_, name), (sample,) in deliveries.items():
        producer = sample.get("producerProvider")
        if (not producer or not name.startswith(producer + "/") or
                sample.get("consumerProvider") != provider or sample.get("forwardingHint") != repo):
            return plain, None
        try:
            ms, count = float(sample["elapsed_ms"]), int(sample["encoded_bytes"])
            late, nack = int(sample["segment_timeouts"]), int(sample["nacks"])
        except (KeyError, ValueError):
            return plain, None
        if not math.isfinite(ms) or ms <= 0 or count <= 0 or min(late, nack) < 0:
            return plain, None
        size += count
        elapsed += ms
        timeouts += late
        nacks += nack
    return plain, dict(repo=repo, objects=len(deliveries), encoded_bytes=size, fetch_ms=elapsed,
                       fetch_mbps=size * 8 / (elapsed * 1000), segment_timeouts=timeouts, nacks=nacks)


def decision_network(log, turn, *, devices=None, repo=None):
    """Read only the exact pre-draw snapshot, never the experiment's hidden topology."""
    rid = turn["request_id"]
    lines = [line for line in log.splitlines()
             if "NDNSF_DI_SAMPLING_INPUT requestId=" + rid + " " in line]
    _check(len(lines) == 1, "INPUT")
    wire = lines[0].split(" snapshotJson=", 1)[1]
    snap, end = json.JSONDecoder().raw_decode(wire)
    _check(snap["request_id"] == rid and
           "sha256:" + hashlib.sha256(wire[:end].encode()).hexdigest() == turn["snapshot_digest"],
           "INPUT_DIGEST")
    offers = {o["provider"]: o for o in snap["provider_offers"]}
    if devices is not None:
        _check(all(p in devices and str(devices[p]["boot"]) == str(o["boot_epoch"])
                   for p, o in offers.items()), "DEVICE_BOOT")
    paths = {(a, b): dict(src=a, dst=b, rtt=[], goodput=[]) for a in offers for b in offers if a != b}
    available = set()
    for observation in snap["eligible_link_observations"]:
        row = observation["row"]
        if row["kind"] not in ("ACTIVE_PROBE_RTT", "ACTIVE_PROBE_GOODPUT"):
            continue
        src, dst = row["src_peer"], row["dst_peer"]
        _check((src, dst) in paths and
               all(str(row[side + "_boot_epoch"]) == str(offers[p]["boot_epoch"])
                   for side, p in (("src", src), ("dst", dst))) and
               row["captured_at_ms"] <= snap["captured_at_ms"] < row["expires_at_ms"], "PATH")
        kind = "rtt" if row["kind"] == "ACTIVE_PROBE_RTT" else "goodput"
        # An unsuccessful probe still has a digest and a reason to retain.
        paths[src, dst][kind].append(row["source_digest"])
        if kind == "rtt":
            valid = row["rtt_ms"] is not None and row["rtt_ms"] > 0
        else:
            valid = (row["probe_rate_status"] in ("MEASURED_GOODPUT", "CONSERVATIVE_BOUND")
                     and row["probe_train_goodput_mbps"] is not None
                     and row["probe_train_goodput_mbps"] > 0)
        if valid:
            available.add((src, dst, kind))
    for (src, dst), path in paths.items():
        path["missing"] = [key for key in ("rtt", "goodput") if (src, dst, key) not in available]
    return dict(request_id=rid, snapshot_digest=turn["snapshot_digest"],
                captured_at_ms=snap["captured_at_ms"], roster=snap["provider_roster"],
                resources={p: o["values"]["resources"] for p, o in offers.items()},
                offers={p: dict(boot=o["boot_epoch"], digest=o.get("offer_digest"),
                                expires_at_ms=o.get("expires_at_ms"),
                                **({"compute_benchmark_v1": o["values"]["compute_benchmark_v1"]}
                                   if "compute_benchmark_v1" in o["values"] else {}),
                                devices=devices[p]["devices"] if devices is not None else None,
                                **{k: o["values"].get(k) for k in (
                                    "capacity_state", "capacity", "residency_state", "residency",
                                    "queue_depth", "estimated_wait_ms", "observations_truncated")})
                        for p, o in offers.items()},
                requester_samples=snap["requester_provider_samples"],
                paths=list(paths.values()), observations=snap["eligible_link_observations"],
                excluded=snap["ineligible_link_observation_count"],
                **_repo_paths(snap, offers, repo))


def slurm_site_record(folder, job):
    """Join the Slurm owner's frozen deployment to timed NFD and interface observations."""
    config = json.loads((folder / "configuration.json").read_text())
    _check(config["platform"]["kind"] == "slurm-apptainer" and
           digest(config) == "sha256:" + job["configuration_sha256"], "SLURM_CONFIG")
    frames = {"before": {}, "after": {}}
    nodes = {n["id"]: n for n in config["nodes"]}
    graph = {}
    for name, node in nodes.items():
        role = "nfd." + name
        if len(role) > 128:
            role = "nfd." + hashlib.sha256(name.encode()).hexdigest()
        _check(node["nfd"]["mode"] == "managed", "SLURM_NFD")
        owner = None
        for phase in frames:
            path = folder / "nodes" / name / ("forwarding-" + phase + ".json")
            audit = json.loads(path.read_text())
            _check(all(audit[k] == job[k] for k in (
                "job_id", "boot_id", "configuration_sha256", "release_sha256")) and
                audit["node_id"] == name and audit["role_id"] == role and
                node["host"] in (audit["host"], audit["host"].split(".")[0]) and
                audit["status"] == "OBSERVED", "SLURM_JOB")
            proc = audit["native_process"]
            identity = {k: proc[k] for k in ("nspid", "pid_namespace", "start_ticks", "exe")}
            _check(owner is None or owner == identity, "SLURM_NFD_RESTART")
            owner = identity
            row = audit["forwarding"]
            _check(row["socket"] == node["nfd"]["socket"] and
                   row["interface"]["address"] == node["nfd"]["address"], "SLURM_INTERFACE")
            doc = ET.fromstring(row["report"])
            _check(all(doc.find("{*}" + k) is not None
                       for k in ("fib", "rib", "faces", "strategyChoices", "cs")), "SLURM_REPORT")
            faces = {}
            for face in doc.findall("{*}faces/{*}face"):
                key = face.findtext("{*}faceId")
                _check(key and key not in faces, "SLURM_FACE")
                faces[key] = dict(remote=face.findtext("{*}remoteUri"),
                                  local=face.findtext("{*}localUri"),
                                  rx=int(face.findtext("{*}byteCounters/{*}incomingBytes")),
                                  tx=int(face.findtext("{*}byteCounters/{*}outgoingBytes")))
            frames[phase][name] = dict(row, owner=identity, counters=faces)
        start, end = (frames[phase][name] for phase in frames)
        _check(start["observed_ns"] < end["observed_ns"], "SLURM_INTERVAL")
        graph[name] = dict(host=node["host"], nfd=node["nfd"],
                           faces={key: [f["local"], f["remote"]]
                                  for key, f in start["counters"].items()})
    _check(graph, "SLURM_NODES")
    return dict(boot_id=job["boot_id"], deployment_id=config["deployment_id"], kind="slurm",
                config_digest=digest(config), topology=graph, topology_digest=digest(graph),
                job=job["job_id"], release=job["release_sha256"], nodes=nodes,
                actors=_actors(config), forwarding=frames, physical_path="UNKNOWN",
                physical_capacity_mbps=None, directions=[])


def gateway_record(sites, uplink):
    """One intact NFD face measures both directions without summing the two endpoints."""
    peer = uplink["window"]["requester_edge"]
    faces = {"local": ("gateway", uplink["face"], uplink["uri"]),
             "peer": (peer["node"], peer["face_id"], peer["remote"])}
    records = {}
    for key, (node, face, remote) in faces.items():
        frames = sites[key]["forwarding"]
        counts = {}
        for when in ("before", "after"):
            frame = frames[when][node]
            if "counters" in frame:
                counters = frame["counters"].get(str(face))
                if counters is None and key == "peer" and when == "after":
                    continue
                _check(counters and counters["remote"] == remote, "GATEWAY_FACE")
                counts[when] = counters["rx"], counters["tx"]
                continue
            lines = [line for line in frame["face"].splitlines()
                     if line.startswith(f"faceid={face} ")]
            if not lines and when == "after" and key == "peer":
                continue  # The on-demand face may disappear when the initiator exits.
            _check(len(lines) == 1 and f"remote={remote} " in lines[0], "GATEWAY_FACE")
            match = re.search(r"in=\{[^}]* (\d+)B\} out=\{[^}]* (\d+)B\}", lines[0])
            _check(match, "GATEWAY_BYTES")
            counts[when] = tuple(map(int, match.groups()))
        delta = None
        if "after" in counts:
            rx, tx = (a - b for a, b in zip(counts["after"], counts["before"]))
            _check(min(rx, tx) >= 0, "GATEWAY_RESET")
            delta = dict(rx_bytes=rx, tx_bytes=tx)
        records[key] = dict(node=node, face_id=face, delta=delta,
                            missing=None if delta else "FACE_ABSENT_AFTER")
    return dict(endpoints=records, transport="NFD_TCP", physical_path="UNKNOWN",
                physical_capacity_mbps=None, scope="NFD_FORWARDING_SNAPSHOTS")


def _verify_followup(turn, inputs, evidence):
    """A second measurement window belongs to the chosen action only."""
    _check(evidence["snapshot"] == turn["snapshot_digest"] and evidence["plan"] == turn["plan"],
           "FOLLOWUP_BINDING")
    actors = set(turn["roles"].values())
    offers = inputs["offers"]
    start = evidence.get("started_at_ms")
    end = evidence["finished_at_ms"]
    rounds = evidence["prior_rounds"]
    status = evidence["status"]
    _check(rounds in (0, 1, 2) and inputs["captured_at_ms"] <= end and
           (start is None or inputs["captured_at_ms"] <= start <= end), "FOLLOWUP_TIME")
    edges = {}
    expected = set()
    for path in evidence["paths"]:
        src, dst = edge = path["src"], path["dst"]
        tag = path["status"]
        _check(src != dst and edge not in edges and {src, dst} <= actors.intersection(offers)
               and tag in ("COVERED", "BUDGET", "OUT_OF_SCOPE", "REQUESTED")
               and type(path["had_rate"]) is bool and type(path["had_rtt"]) is bool
               and (tag == "COVERED") == (path["had_rate"] and path["had_rtt"]), "FOLLOWUP_PATH")
        edges[edge] = path
        if tag == "REQUESTED":
            if not path["had_rate"]:
                expected.add(("ACTIVE_PROBE_GOODPUT", src, dst))
            if not path["had_rtt"]:
                expected.add(("ACTIVE_PROBE_RTT", dst, src))
    _check(edges and list(edges) == sorted(edges) and len(expected) <= 16 and
           (not expected or rounds < 2) and
           ((not expected and status == "NOT_REQUESTED" and start is None) or
            (expected and status == "DEADLINE" and start is None) or
            (expected and status in ("RETURNED", "NO_RESPONSE", "EXPIRED", "REJECTED")
             and start is not None)), "FOLLOWUP_SCOPE")
    seen = {sample["row"].get("source_digest") for sample in inputs["observations"]}
    for observation in evidence["observations"]:
        row = observation["row"]
        kind, src, dst = key = row["kind"], row["src_peer"], row["dst_peer"]
        direction = ("REQUESTER_RESPONDER_ROUND_TRIP" if kind == "ACTIVE_PROBE_RTT"
                     else "PAYLOAD_SOURCE_TO_RECEIVER")
        observer = src if kind == "ACTIVE_PROBE_RTT" else dst
        _check(status == "RETURNED" and key in expected and
               observation["source_kind"] == "TARGETED_RESPONSE" and
               observation["reported_by"] == observer and row["source_digest"] and
               row["source_digest"] not in seen and row["direction_semantics"] == direction and
               start <= row["captured_at_ms"] <= end < row["expires_at_ms"] and
               all(str(row[side + "_boot_epoch"]) == str(offers[p]["boot"])
                   for side, p in (("src", src), ("dst", dst))), "FOLLOWUP_SAMPLE")
        seen.add(row["source_digest"])
        expected.remove(key)


def bind_network(record, sites, log, *, uplink=None, verified=None, shared_logs=None,
                 native_logs=None):
    """Bind each outcome to its own network, even when successive runs share a design."""
    _check(sites.keys() == record["boots"].keys() == record["config"].keys()
           and all(site["boot_id"] == record["boots"][key] and
                   site["config_digest"] == record["config"][key] for key, site in sites.items()),
           "ATTEMPT")
    _check((len(sites) == 1 and uplink is None) or
           (set(sites) == {"local", "peer"} and uplink and
            uplink["edge"]["boot_id"] == sites["peer"]["boot_id"] and
            "sha256:" + uplink["edge"]["configuration_sha256"] == sites["peer"]["config_digest"]),
           "UPLINK")
    if uplink and sites["peer"].get("kind") == "slurm":
        _check(all(binding["job_id"] == sites["peer"]["job"] and
                   binding["release_sha256"] == sites["peer"]["release"]
                   for binding in (uplink["edge"], uplink["window"])), "SLURM_UPLINK")
    graph = dict(schema="spec295-network-v1", attempt_id=record["attempt_id"], sites=sites,
                 uplink=uplink, counter_scope="site_deployment")
    if uplink:
        graph["gateway"] = gateway_record(sites, uplink)
    repos = [a["identity"] for site in sites.values() for a in site["actors"]
             if a["kind"] == "repo"]
    sources = set(shared_logs or {}) | set(native_logs or {})
    _check(len(repos) <= 1 and (not sources or repos) and
           not set(shared_logs or {}).intersection(native_logs or {}), "REPO_OWNER")
    graph["request_inputs"] = {}
    turns = []
    if verified is not None:
        _check(len(verified) == len(record["turns"]), "VERIFIED_COUNT")
    for index, turn in enumerate(record["turns"]):
        devices = None
        if verified is not None:
            result = verified[index]
            _check(result["requestId"] == turn["request_id"] and
                   result["planDigest"] == turn["plan"] and result["elapsedMs"] == turn["elapsed_ms"]
                   and result["sample"]["snapshot_digest"] == turn["snapshot_digest"], "VERIFIED")
            devices = result["offers"]
            turn = dict(turn, execution=result["roles"])
        inputs = decision_network(log, turn, devices=devices, repo=repos[0] if repos else None)
        rid = turn["request_id"]
        marker = "NDNSF_DI_SAMPLING_FOLLOWUP requestId=" + rid + " evidenceJson="
        rows = [line.split(marker, 1)[1] for line in log.splitlines() if marker in line]
        if rows:
            _check(len(rows) == 1, "FOLLOWUP_DUPLICATE")
            evidence, _ = json.JSONDecoder().raw_decode(rows[0])
            _verify_followup(turn, inputs, evidence)
            graph.setdefault("sampling_followups", {})[rid] = evidence
        if shared_logs is not None or native_logs is not None:
            _check(set(turn["roles"].values()) <= sources, "REPO_LOG")
        if shared_logs:
            transfers = {}
            for provider, trace in shared_logs.items():
                roles = {role for role, actor in turn["roles"].items() if actor == provider}
                transfers[provider] = shared_transfers(trace, rid, roles)
            graph.setdefault("shared_transfers", {})[rid] = transfers
        if native_logs:
            bundles = {p: _native_bundles(trace, turn, p, repos[0])
                       for p, trace in native_logs.items()}
            graph.setdefault("native_bundle_bytes", {})[rid] = {
                p: count for p, (count, _) in bundles.items() if count is not None}
            rates = {p: rate for p, (_, rate) in bundles.items() if rate is not None}
            if rates:
                graph.setdefault("native_bundle_delivery", {})[rid] = rates
        providers = {a["identity"] for site in sites.values() for a in site["actors"]
                     if a["kind"] == "provider"}
        _check(set(inputs["roster"]) == providers, "PROVIDERS")
        graph["request_inputs"][turn["request_id"]] = digest(inputs)
        turns.append(dict(turn, network_inputs=inputs))
    graph_id = digest(graph)
    for turn in turns:
        turn["network_digest"] = graph_id
    return dict(record, network_digest=graph_id, network=graph, turns=turns)


def verify_network(record):
    """Reject missing or substituted run evidence before exporting any training rows."""
    graph = record.get("network")
    _check(graph and graph["schema"] == "spec295-network-v1" and
           graph["attempt_id"] == record["attempt_id"] and
           digest(graph) == record["network_digest"], "DIGEST")
    _check(graph["sites"] and graph["sites"].keys() == record["boots"].keys()
           == record["config"].keys(), "SITES")
    for key, site in graph["sites"].items():
        _check(site["boot_id"] == record["boots"][key] and
               site["config_digest"] == record["config"][key] and
               (site["directions"] or (site.get("kind") == "slurm" and site["forwarding"])) and
               site["topology"], "SITE")
    _check(len(graph["request_inputs"]) == len(record["turns"]), "TURN_COUNT")
    followups = graph.get("sampling_followups", {})
    _check(followups.keys() <= graph["request_inputs"].keys(), "FOLLOWUP_REQUEST")
    for turn in record["turns"]:
        inputs = turn["network_inputs"]
        if turn["request_id"] in followups:
            _verify_followup(turn, inputs, followups[turn["request_id"]])
        _check(turn["network_digest"] == record["network_digest"] and
               graph["request_inputs"].get(turn["request_id"]) == digest(inputs) and
               inputs["request_id"] == turn["request_id"] and
               inputs["snapshot_digest"] == turn["snapshot_digest"], "TURN")


def repo_logs(folder, configs):
    """Resolve each Repo consumer from the site that actually ran it."""
    if not any(a["kind"] == "repo" for cfg in configs for a in cfg["actors"]):
        return {}
    logs = {}
    for config in configs:
        for actor in config["actors"]:
            if actor["external"] or actor["kind"] != "provider":
                continue
            shared = "experiment-shared-model" in actor.get("parameters", {})
            group = logs.setdefault("shared_logs" if shared else "native_logs", {})
            provider = actor["identity"]
            _check(provider not in group, "REPO_OWNER")
            group[provider] = (folder / (actor["id"] + ".log")).read_text()
    return logs


def joined_attempt(folder, local_evidence, peer_evidence, local_topology):
    """Recheck a field attempt from the two manager directories, including resolved defaults."""
    def read(name):
        return json.loads((folder / (name + ".json")).read_text())

    record = read("attempt")
    sites = {}
    for name, directory, topo in (("local", local_evidence, local_topology),
                                  ("peer", peer_evidence, peer_evidence / "topology.conf")):
        up = read(name + "-up")
        check = read(name + "-check")
        _check(up["boot_id"] == record["boots"][name] and
               up["deployment_id"] == check["deployment_id"] == record["attempt_id"] and
               check["configuration_digest"] == record["config"][name], "OWNER")
        if name == "peer" and "job_reference" in up:
            sites[name] = slurm_site_record(directory, up["job_reference"])
            _check(sites[name]["deployment_id"] == up["deployment_id"], "SLURM_DEPLOYMENT")
        else:
            sites[name] = site_record(directory, topo, boot=up["boot_id"],
                                      config_digest=check["configuration_digest"])
    configs = [json.loads((directory / "configuration.json").read_text())
               for directory in (local_evidence, peer_evidence)]
    outcome = bind_network(record, sites, (folder / "requester.log").read_text(),
                           **repo_logs(folder, configs),
                           uplink=read("uplink"), verified=read("verified")["turns"])
    verify_network(outcome)
    return outcome


if __name__ == "__main__":
    import argparse
    from pathlib import Path

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("joined", type=Path, help="verified attempt and both owner receipts")
    parser.add_argument("local", type=Path, help="local manager evidence for this boot")
    parser.add_argument("peer", type=Path, help="peer evidence including topology.conf")
    parser.add_argument("topology", type=Path, help="local topology.conf")
    args = parser.parse_args()
    print(json.dumps(joined_attempt(args.joined, args.local, args.peer, args.topology),
                     sort_keys=True, allow_nan=False))
