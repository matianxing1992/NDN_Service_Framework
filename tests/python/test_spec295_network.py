"""Host-only joins of native manager records and decision-time observations."""
import hashlib
import json
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "Experiments"))
import spec295_network as network


def fixture(folder):
    def put(name, data):
        (folder / (name + ".json")).write_text(json.dumps(data))

    topology = folder / "topology.conf"
    topology.write_text("[nodes]\na: _\nb: _\n[links]\na:b\n")
    edges = []
    frame = {}
    interfaces = []
    for src, dst in (("a", "b"), ("b", "a")):
        edge = {"from": src, "to": dst, "delay_us": 50, "mbps": 1000,
                "loss_percent": 1, "queue_packets": 4096}
        edges.append(edge)
        frame[src] = dict(host=src, cs="capacity=0", face="udp", fib="/",
                          links=[dict(peer=dst, ip=src, peer_ip=dst)])
        qdisc = dict(root=True, kind="netem", handle="7:", bytes=2, packets=1, drops=0,
                     overlimits=0, requeues=0, backlog=0, qlen=0, options={
                         "rate": {"rate": 125000000}, "limit": 4096,
                         "delay": {"delay": 0.000049}, "loss-random": {"loss": 0.01}})
        interfaces.append(dict(source=src, dev=src, peer=dst, observed_ns=1, target=edge,
                               route=dict(prefsrc=src, dev=src, dst=dst), qdiscs=[qdisc]))
    platform = dict(kind="minindn", egress=edges,
                    topology_sha256="sha256:" + hashlib.sha256(topology.read_bytes()).hexdigest())
    config = dict(deployment_id="test", platform=platform,
                  nodes=[dict(host=h, id=h, cpus=1, gpu_devices=[]) for h in frame],
                  actors=[dict(external=False, identity="/" + h, kind="provider", node=h,
                               parameters={}, resources={}) for h in frame])
    signature = network.digest(config)
    put("configuration", config)
    put("operation", dict(boot_id="boot", deployment_id="test", configuration_sha256=signature[7:]))
    put("routes", dict(commands=[dict(exit_code=0)]))
    for phase in ("before", "after"):
        put("forwarding-" + phase, frame)
    put("egress-initial", dict(interfaces=interfaces))
    for interface in interfaces:
        interface["observed_ns"] += 1
        interface["qdiscs"][0]["bytes"] += 6
    put("egress-final", dict(interfaces=interfaces))
    return topology, signature


@pytest.mark.parametrize("fault", ["missing", "route", "rate", "loss", "reset", "topology", "boot"])
def test_invalid_site(tmp_path, fault):
    topo, signature = fixture(tmp_path)
    path = tmp_path / "egress-final.json"
    data = json.loads(path.read_text())
    rows = data["interfaces"]
    q = rows[0]["qdiscs"][0]
    if fault == "missing":
        rows.pop()
    if fault == "route":
        rows[0]["route"]["dev"] = "other"
    if fault == "rate":
        q["options"]["rate"]["rate"] = 100
    if fault == "loss":
        q["options"].pop("loss-random")
    if fault == "reset":
        q["bytes"] = 0
    if fault == "topology":
        topo.write_text("other")
    path.write_text(json.dumps(data))
    with pytest.raises(ValueError, match="SPEC295_NETWORK"):
        network.site_record(tmp_path, topo, boot="bad" if fault == "boot" else "boot",
                            config_digest=signature)


def test_bind_each_snapshot_and_separate_missing_from_zero(tmp_path):
    topo, signature = fixture(tmp_path)
    site = network.site_record(tmp_path, topo, boot="boot", config_digest=signature)
    assert site["directions"][0]["intervals"][0]["bytes"] == 6
    snap = dict(request_id="r", captured_at_ms=3, provider_roster=["/a", "/b"],
                provider_offers=[dict(provider=p, boot_epoch=1, values={"resources": {}})
                                 for p in ("/a", "/b")], requester_provider_samples=[],
                ineligible_link_observation_count=0, eligible_link_observations=[
                    {"row": dict(kind="ACTIVE_PROBE_RTT", src_peer="/a", dst_peer="/b",
                                 src_boot_epoch=1, dst_boot_epoch=1, captured_at_ms=2,
                                 expires_at_ms=5, rtt_ms=3, source_digest="id")}])
    probe = dict(snap["eligible_link_observations"][0]["row"], kind="ACTIVE_PROBE_GOODPUT",
                 source_digest="failed", probe_rate_status="UNKNOWN",
                 probe_rate_reason="ARRIVAL_DISPERSION_UNSTABLE", probe_train_goodput_mbps=None)
    snap["eligible_link_observations"].append({"row": probe})
    wire = json.dumps(snap)
    turn = dict(request_id="r", snapshot_digest="sha256:" + hashlib.sha256(wire.encode()).hexdigest())
    log = "NDNSF_DI_SAMPLING_INPUT requestId=r snapshotJson=" + wire
    attempt = dict(attempt_id="run", config={"local": signature}, boots={"local": "boot"},
                   turns=[turn])
    with pytest.raises(ValueError, match="DIGEST"):
        network.verify_network(attempt)
    devices = {p: dict(boot=1, devices=[]) for p in ("/a", "/b")}
    devices["/b"]["devices"] = [{"device": "cuda:0", "free_memory_mb": 8192}]
    inputs = network.decision_network(log, turn, devices=devices)
    assert inputs["offers"]["/b"]["devices"][0]["free_memory_mb"] == 8192
    devices["/a"]["boot"] = 2
    with pytest.raises(ValueError, match="DEVICE_BOOT"):
        network.decision_network(log, turn, devices=devices)
    result = network.bind_network(attempt, {"local": site}, log)
    network.verify_network(result)
    inputs = result["turns"][0]["network_inputs"]
    assert "topology" not in inputs
    assert inputs["paths"][0]["goodput"] == ["failed"]
    assert [p["missing"] for p in inputs["paths"]] == [["goodput"], ["rtt", "goodput"]]
    inputs["observations"][0]["row"]["rtt_ms"] = 0
    with pytest.raises(ValueError, match="TURN"):
        network.verify_network(result)
    with pytest.raises(ValueError, match="INPUT_DIGEST"):
        network.bind_network(attempt, {"local": site}, log.replace("3", "9"))


def test_counters_use_one_stable_gateway_face_and_allow_peer_shutdown():
    def frame(value):
        line = (f"faceid=3 remote=target counters={{in={{1i 1d 0n {value}B}} "
                f"out={{1i 1d 0n {2 * value}B}}}}") if value else ""
        return {"gateway": {"face": line}}

    sites = {"local": dict(forwarding=dict(before=frame(10), after=frame(30))),
             "peer": dict(forwarding=dict(before=frame(2), after=frame(None)))}
    uplink = dict(face=3, uri="target", window=dict(
        requester_edge=dict(face_id=3, remote="target", node="gateway")))
    endpoints = network.gateway_record(sites, uplink)["endpoints"]
    assert endpoints["local"]["delta"] == {"rx_bytes": 20, "tx_bytes": 40}
    assert endpoints["peer"]["delta"] is None
    sites["local"]["forwarding"]["after"] = frame(1)
    with pytest.raises(ValueError, match="GATEWAY_RESET"):
        network.gateway_record(sites, uplink)


def test_direction_rows_keep_tc_rounding_and_switch_epochs(tmp_path):
    topo, signature = fixture(tmp_path)
    site = network.site_record(tmp_path, topo, boot="boot", config_digest=signature)
    rows = list(network.direction_rows(site))
    assert [(r["src"], r["dst"], r["bytes"]) for r in rows] == [("a", "b", 6), ("b", "a", 6)]
    assert rows[0]["target_delay_us"] == 50 and rows[0]["tc_delay_us"] == pytest.approx(49)
    assert rows[0]["tc_loss_pct"] == 1 and rows[0]["tc_mbps"] == 1000
    edge = site["directions"][0]
    edge["target"]["next_mbps"] = 100
    edge["observations"]["switch"] = dict(edge["observations"]["initial"], options={
        "rate": {"rate": 12500000}, "limit": 4096})
    edge["intervals"][0]["start"] = "switch"
    rows = list(network.direction_rows(site))
    assert [r["target_mbps"] for r in rows] == [100, 1000]
    assert [r["tc_mbps"] for r in rows] == [100, 1000]


def test_repo_benchmark_identity_includes_transfer(tmp_path):
    topo, config_digest = fixture(tmp_path)
    path = tmp_path / "operation.json"
    op = json.loads(path.read_text())
    config = json.loads((tmp_path / "configuration.json").read_text())
    benchmark = dict(phase="read", file_bytes=1024)
    signature = network.digest(dict(config, repo_benchmark=benchmark))
    op.update(operation="repo-benchmark", configuration_sha256=signature[7:],
              repo_benchmark=benchmark)
    path.write_text(json.dumps(op))
    site = network.site_record(tmp_path, topo, boot="boot", config_digest=signature)
    assert site["config_digest"] == signature != config_digest
    benchmark["file_bytes"] += 1
    path.write_text(json.dumps(op))
    with pytest.raises(ValueError, match="SITE"):
        network.site_record(tmp_path, topo, boot="boot", config_digest=signature)


def test_slurm_forwarding_bound_to_owner_and_gateway(tmp_path):
    node = dict(id="edge", host="gpu", nfd=dict(mode="managed", socket="/tmp/edge",
                                                address="192.0.2.1"))
    config = dict(platform=dict(kind="slurm-apptainer"), deployment_id="x", nodes=[node],
                  actors=[])
    job = dict(job_id="12", configuration_sha256=network.digest(config)[7:],
               release_sha256="a" * 64, boot_id="b")
    (tmp_path / "configuration.json").write_text(json.dumps(config))
    folder = tmp_path / "nodes" / "edge"
    folder.mkdir(parents=True)
    for index, phase in enumerate(("before", "after")):
        xml = ('<nfdStatus xmlns="ndn:/localhost/nfd/status/1"><fib/><rib/><cs/>'
               '<strategyChoices/><faces><face><faceId>8</faceId><localUri>edge</localUri>'
               '<remoteUri>gateway</remoteUri><byteCounters>'
               f'<incomingBytes>{index + 1}</incomingBytes><outgoingBytes>{index + 2}</outgoingBytes>'
               '</byteCounters></face></faces></nfdStatus>')
        audit = dict(job, node_id="edge", role_id="nfd.edge", status="OBSERVED", host="gpu.test",
                     native_process=dict(nspid=[2], pid_namespace="ns", start_ticks=3, exe="nfd"),
                     forwarding=dict(observed_ns=100 + index, socket="/tmp/edge", report=xml,
                                     interface=dict(address="192.0.2.1")))
        path = folder / ("forwarding-" + phase + ".json")
        path.write_text(json.dumps(audit))
    site = network.slurm_site_record(tmp_path, job)
    assert site["forwarding"]["after"]["edge"]["counters"]["8"]["rx"] == 2
    uplink = dict(face=2, uri="local", window=dict(
        requester_edge=dict(face_id=8, remote="gateway", node="edge")))
    line = "faceid=2 remote=local in={1i 1B} out={1i 1B}"
    local = dict(forwarding={phase: {"gateway": dict(face=line)} for phase in ("before", "after")})
    gateway = network.gateway_record({"local": local, "peer": site}, uplink)
    assert gateway["endpoints"]["peer"]["delta"] == dict(rx_bytes=1, tx_bytes=1)
    with pytest.raises(ValueError, match="SLURM_JOB"):
        network.slurm_site_record(tmp_path, dict(job, job_id="77"))
    audit["native_process"]["start_ticks"] += 1
    path.write_text(json.dumps(audit))
    with pytest.raises(ValueError, match="SLURM_NFD_RESTART"):
        network.slurm_site_record(tmp_path, job)


def test_repo_ack_is_history_and_cannot_fill_a_missing_request_probe():
    common = dict(captured_at_ms=4, expires_at_ms=8, observer_peer="/a", observer_boot_epoch=1)
    rtt = dict(common, src_peer="/a", dst_peer="/repo", src_boot_epoch=1, dst_boot_epoch=9,
               kind="ACTIVE_PROBE_RTT", rtt_ms=3)
    train = dict(common, src_peer="/repo", dst_peer="/a", src_boot_epoch=9, dst_boot_epoch=1,
                 kind="ACTIVE_PROBE_GOODPUT", probe_signature_valid=True, probe_segments_sent=4,
                 probe_rate_status="UNKNOWN", probe_train_goodput_mbps=None)
    offers = {"/a": dict(boot_epoch=1, values=dict(repo_probe_v1=[rtt, train]))}

    def read(now, live=None):
        snap = dict(captured_at_ms=now, repo_path_observations=[])
        if live is not None:
            snap["repo_path_observations"].append(dict(
                row=dict(rtt, dst_boot_epoch=live), reported_by="/a", source_kind="TARGETED_RESPONSE"))
        return network._repo_paths(snap, offers, "/repo")["repo_paths"]["/a"]

    assert read(5)["missing"] == ["rtt", "train", "prior_read"]
    assert read(5)["history_status"] == "BOOT_UNCONFIRMED"
    assert read(5, 9)["history_status"] == "BOOT_CONFIRMED"
    assert read(5, 9)["history"][1]["source_kind"] == "ACK_HISTORY"
    assert read(5, 10)["history_status"] == "BOOT_CHANGED" and "history" not in read(5, 10)
    assert read(8)["history_status"] == "EXPIRED" and "history" not in read(8)
    train["src_peer"] = "/b"
    with pytest.raises(ValueError, match="REPO_ACK_BINDING"):
        read(5)


def test_repo_observations_bind_both_endpoints_and_keep_missing_distinct():
    offers = {"/a": dict(boot_epoch=1), "/b": dict(boot_epoch=2)}
    src = dict(src_peer="/repo", dst_peer="/a", src_boot_epoch=9, dst_boot_epoch=1,
               captured_at_ms=4, expires_at_ms=7)
    rtt = dict(src, src_peer="/a", dst_peer="/repo", src_boot_epoch=1, dst_boot_epoch=9,
               kind="ACTIVE_PROBE_RTT", rtt_ms=3)
    train = dict(src, kind="ACTIVE_PROBE_GOODPUT", probe_rate_status="UNKNOWN",
                 probe_train_goodput_mbps=20)
    read = dict(src, kind="DATA_FETCH", goodput_mbps=40, encoded_bytes=12345, tail_bytes=12000)
    snap = dict(captured_at_ms=5, repo_path_observations=[
        dict(row=row, reported_by="/a", source_kind="TARGETED_RESPONSE")
        for row in (rtt, train, read)])
    result = network._repo_paths(snap, offers, "/repo")["repo_paths"]
    assert result["/a"]["missing"] == ["train"]
    assert result["/b"]["missing"] == ["rtt", "train", "prior_read"]
    assert result["/a"]["observations"][2]["row"]["goodput_mbps"] == 40
    for bad in (dict(src_boot_epoch=10), dict(dst_boot_epoch=2), dict(dst_peer="/b"),
                dict(expires_at_ms=5), dict(captured_at_ms=6), dict(src_peer="/other")):
        original = dict(train)
        train.update(bad)
        with pytest.raises(ValueError, match="REPO_PATH"):
            network._repo_paths(snap, offers, "/repo")
        train.update(original)
    with pytest.raises(ValueError, match="REPO_OWNER"):
        network._repo_paths(snap, offers, None)


def test_shared_downloads_match_role_and_request():
    verified = "NDNSF_DI_SHARED_MODEL_VERIFIED session=r digest=a bytes=77\n"
    ready = "NDNSF_DI_SHARED_MODEL_READY requestId=r role=/s verifiedBytes=77 acquisitionUs=340\n"
    warm = "NDNSF_DI_SHARED_MODEL_READY requestId=w role=/s verifiedBytes=0 acquisitionUs=12\n"
    log = verified + ready + warm
    assert network.shared_transfers(log, "r", ["/s"])["/s"]["verified_bytes"] == 77
    assert network.shared_transfers(log, "w", ["/s"])["/s"]["verified_bytes"] == 0
    assert network.shared_transfers(log, "other", []) == {}
    for invalid in (verified + log, ready, verified, log.replace("role=/s", "role=/t")):
        with pytest.raises(ValueError, match="REPO_"):
            network.shared_transfers(invalid, "r", ["/s"])


def test_mixed_repo_paths_separate_plaintext_from_shared_ciphertext(tmp_path):
    from export_spec295_network import _results

    turn = dict(request_id="r", plan="p", roles={"/gpu": "/b", "/cpu": "/a"})
    binding = "requestId=r provider=/b role=/gpu planDigest=p attemptEpoch=1"
    fetch = f"NDNSF_DI_PROVIDER_MATERIAL_FETCH {binding} kind=material-bundle name=/obj"
    trace = "".join(f"{fetch} status={status} expectedDigest=h{data}\n"
                    for status, data in (("begin", ""), ("returned", " digest=h bytes=64"),
                                         ("verified", " digest=h bytes=64")))
    unpack = trace.replace("material-bundle", "material-payload")
    reuse = f"NDNSF_DI_PROVIDER_PREPARATION phase=RUNNER_REUSE_HIT {binding}\n"

    def read(log):
        return network.native_bundle_bytes(log, turn, "/b")

    cpu = dict(kind="provider", external=False, id="cpu", identity="/a",
               parameters={"experiment-shared-model": "local"})
    gpu = dict(kind="provider", external=False, id="gpu", identity="/b")
    local = dict(actors=[dict(kind="repo", external=False), cpu, dict(gpu, external=True)])
    peer = dict(actors=[gpu, dict(cpu, external=True)])
    (tmp_path / "gpu.log").write_text(trace)
    (tmp_path / "cpu.log").write_text("shared")
    assert network.repo_logs(tmp_path, [local, peer]) == {
        "native_logs": {"/b": trace}, "shared_logs": {"/a": "shared"}}
    assert network.repo_logs(tmp_path, [peer]) == {}
    assert read(trace + unpack) == 64
    assert read(reuse) == 0
    assert read(unpack) is None
    assert read(trace.replace("requestId=r", "requestId=x")) is None
    for invalid in (trace + trace, trace + reuse, trace.splitlines()[0],
                    trace.replace("planDigest=p", "planDigest=q"),
                    trace.replace("provider=/b", "provider=/a"),
                    trace.replace("digest=h", "digest=x"), trace.replace("role=/gpu", "role=/cpu")):
        with pytest.raises(ValueError, match="REPO_"):
            read(invalid)
    graph = dict(sites={}, shared_transfers={"r": {"/a": {"/cpu": dict(verified_bytes=0)}}},
                 native_bundle_bytes={"r": {"/b": read(trace)}})
    row, = _results(dict(turns=[turn], scope="mechanism"), graph, {})
    assert json.loads(row["verified_download_bytes"]) == {"/a": 0}
    assert row["shared_acquisition"] == ""
    graph["shared_transfers"]["r"]["/a"]["/cpu"] = dict(verified_bytes=2000, acquisition_us=8000)
    row, = _results(dict(turns=[turn], scope="mechanism"), graph, {})
    assert json.loads(row["shared_acquisition"])["/a"]["/cpu"]["acquisition_mbps"] == 2
    assert json.loads(row["native_bundle_plaintext_bytes"]) == {"/b": 64}


def test_export_preserves_failed_attempt_and_does_not_split_gateway_totals():
    from export_spec295_network import export_rows

    diagnostic = dict(attempt_id="x", scope="manager-only", sites={"local": dict(
        boot_id="boot", missing="NO_COUNTERS", egress=[
            {"from": "a", "to": "b", "mbps": 50, "delay_us": 25}])},
        failure="lost", gateway={"endpoints": {"local": {"delta": {"rx_bytes": 11}}}})
    index = dict(attempt="x", scope="manager-only", sha256=network.digest(diagnostic),
                 network_digest=None, diagnostic_only=True, path="x.json",
                 missing={"local": "NO_COUNTERS"})
    item = dict(index=index, record=diagnostic)
    row, = export_rows([item])
    assert row["failure"] == "lost" and row["request"] is None and row["diagnostic_only"]
    assert row["directed_links_mbps_delay_us"] == "local a>b=50/25"
    assert not list(export_rows([item], intervals=True))
    assert not list(export_rows([item], paths=True))
    diagnostic["owners"] = {"local": dict(execution="FAILED", failure=diagnostic.pop("failure")),
                            "peer": dict(execution="FAILED", failure="no face")}
    diagnostic["requests"] = [dict(requestId=r) for r in ("r1", "r2")]
    with pytest.raises(ValueError, match="inconsistent"):
        list(export_rows([item]))
    index["sha256"] = network.digest(diagnostic)
    rows = list(export_rows([item]))
    assert json.loads(rows[0]["failure"]) == {"local": "lost", "peer": "no face"}
    assert [(r["request"], r["deployment_gateway_rx_bytes"]) for r in rows] == [
        ("r1", 11), ("r2", 11)]
    with pytest.raises(ValueError, match="inconsistent"):
        list(export_rows([item, item]))


def test_export_distinguishes_probe_direction_missing_and_rejected_rate():
    from export_spec295_network import _observations

    def actor(identity, kind):
        return dict(identity=identity, kind=kind)

    graph = dict(sites={"local": dict(actors=[actor("/r", "requester"), actor("/s", "repo")]),
                        "peer": dict(actors=[actor("/p", "provider")])})
    samples = [dict(provider="/p", sample=dict(kind="ACK_RTT", observed_at_ms=2, rtt_ms=4))]
    probe = dict(kind="ACTIVE_PROBE_GOODPUT", src_peer="/s", dst_peer="/p",
                 captured_at_ms=3, expires_at_ms=7, probe_rate_status="UNKNOWN",
                 probe_rate_reason="CLOCK_RESOLUTION", probe_train_goodput_mbps=10)
    read = dict(kind="DATA_FETCH", src_peer="/s", dst_peer="/p", captured_at_ms=1,
                expires_at_ms=8, goodput_mbps=20)
    path = dict(repo="/s", observations=[dict(row=r, source_kind="TARGETED_RESPONSE",
                                              reported_by="/p") for r in (probe, read)])
    inputs = dict(captured_at_ms=4, offers={"/p": {}}, requester_samples=samples,
                  observations=[], paths=[], repo_paths={"/p": path})
    record = dict(turns=[dict(network_inputs=inputs, request_id="q", snapshot_digest="f")])
    rows = list(_observations(record, graph, {}))
    assert len(rows) == 4
    by_kind = {r["kind"]: r for r in rows}
    ack, rtt = by_kind["ACK_RTT"], by_kind["ACTIVE_PROBE_RTT"]
    train, fetch = by_kind["ACTIVE_PROBE_GOODPUT"], by_kind["DATA_FETCH"]
    assert (ack["src"], ack["dst"], ack["rtt_ms"], ack["age_ms"]) == ("/r", "/p", 4, 2)
    assert (rtt["src"], rtt["dst"], rtt["status"]) == ("/p", "/s", "MISSING")
    assert train["src_site"] == "local" and train["dst_site"] == "peer"
    assert train["status"] == "UNKNOWN" and train["train_mbps"] is None
    assert train["reason"] == "CLOCK_RESOLUTION" and train["expires_ms"] == 7
    assert fetch["prior_fetch_mbps"] == 20 and fetch["train_mbps"] is None


def test_bind_deployment_ids_to_distinct_topology_host_names(tmp_path):
    topo, _ = fixture(tmp_path)

    def update(name, edit):
        path = tmp_path / (name + ".json")
        value = json.loads(path.read_text())
        edit(value)
        path.write_text(json.dumps(value))
        return network.digest(value)

    def rename(config):
        config["nodes"][0]["id"] = "worker"
        config["actors"][0]["node"] = "worker"

    signature = update("configuration", rename)
    update("operation", lambda op: op.update(configuration_sha256=signature[7:]))
    for phase in ("before", "after"):
        update("forwarding-" + phase, lambda f: f.update(worker=f.pop("a")))
    for phase in ("initial", "final"):
        update("egress-" + phase, lambda v: v["interfaces"][0].update(source="worker"))
    site = network.site_record(tmp_path, topo, boot="boot", config_digest=signature)
    assert site["nodes"]["a"]["id"] == "worker"
    assert next(network.direction_rows(site))["src"] == "a"
    update("egress-final", lambda v: v["interfaces"][0].update(source="b"))
    with pytest.raises(ValueError, match="INTERFACE"):
        network.site_record(tmp_path, topo, boot="boot", config_digest=signature)


def test_benchmarks_export_all_acks_and_do_not_impute_old_or_expired_scores():
    from export_spec295_network import _benchmarks

    score = dict(device="cuda:0", score_ms=20, parts_ms=[4]*5, measured_at_ms=800,
                 expires_at_ms=1100, measurement_id="mid", suite_digest="suite")
    offer = dict(boot=1, digest="offer", expires_at_ms=1200)
    inputs = dict(captured_at_ms=1000, offers={
        "/a": offer, "/b": dict(offer, compute_benchmark_v1=[score])})
    turn = dict(request_id="req", snapshot_digest="snap", network_inputs=inputs,
                receipt=dict(action=["Single", [1], [], [["/a", "onnxruntime-cpu", "cpu"]]]))
    record = dict(environment="e", split="train", turns=[turn])
    a, b = _benchmarks(record, {})
    assert a["selected"] and a["reason"] == "NOT_REPORTED" and a["score_ms"] is None
    assert not b["selected"] and b["source"] == "ACK_MEASURED" and b["age_ms"] == 200
    assert b["score_ms"] == 20 and b["device"] == "cuda:0" and b["measurement_id"] == "mid"
    inputs["captured_at_ms"] = 1100
    _, b = _benchmarks(record, {})
    assert b["score_ms"] is None and b["reason"] == "EXPIRED"


@pytest.mark.parametrize("fault", [None, "expired", "wrong_boot", "replay", "reporter",
                                   "direction", "duplicate_digest", "zero_bound"])
def test_export_data_direction_uses_receiver_rtt_and_separates_bounds(fault):
    from export_spec295_network import _paths

    def sample(src, dst, key, **values):
        rtt = "rtt_ms" in values
        row = dict(kind="ACTIVE_PROBE_RTT" if rtt else "ACTIVE_PROBE_GOODPUT",
                   src_peer=src, dst_peer=dst, src_boot_epoch=1, dst_boot_epoch=1,
                   direction_semantics=("REQUESTER_RESPONDER_ROUND_TRIP" if rtt
                                        else "PAYLOAD_SOURCE_TO_RECEIVER"),
                   source_digest=key, captured_at_ms=3, expires_at_ms=9, **values)
        return dict(reported_by=src if rtt else dst, row=row)

    samples = [
        sample("a", "b", "ra", rtt_ms=9),
        sample("b", "a", "rb", rtt_ms=2),
        sample("a", "b", "ga", probe_rate_status="MEASURED_GOODPUT",
               probe_train_goodput_mbps=78),
        sample("b", "a", "gb", probe_rate_status="CONSERVATIVE_BOUND",
               probe_train_goodput_mbps=17)]
    inputs = dict(observations=samples, offers={p: dict(boot="1") for p in "ab"},
                  captured_at_ms=5, resources={"a": {}, "b": {}})
    turn = dict(network_inputs=inputs, receipt=dict(action=["PP", [1, 1], [[1, 2], []], []]),
                request_id="q", snapshot_digest="s", elapsed_ms=20, selection_to_terminal_ms=12)
    record = dict(environment="test", purpose="train", turns=[turn])

    def rows():
        return list(_paths(record, {"sites": {}}, {}))

    if fault == "expired":
        samples[1]["row"]["expires_at_ms"] = 5
    elif fault == "wrong_boot":
        samples[2]["row"]["src_boot_epoch"] = 2
    elif fault == "replay":
        samples.append(samples[1])
    elif fault == "reporter":
        samples[2]["reported_by"] = "a"
    elif fault == "direction":
        samples[1]["row"]["direction_semantics"] = "PAYLOAD_SOURCE_TO_RECEIVER"
    elif fault == "duplicate_digest":
        samples[2]["row"]["source_digest"] = "ra"
    elif fault == "zero_bound":
        samples[3]["row"]["probe_train_goodput_mbps"] = 0
    if fault:
        with pytest.raises(ValueError, match="peer (observation|rate)"):
            rows()
        return
    ab, ba = rows()
    assert (ab["rtt_initiator"], ab["rtt_ms"], ab["rtt_digest"]) == ("b", 2, "rb")
    assert (ab["data_mbps"], ab["bound_mbps"], ab["train_digest"]) == (78, None, "ga")
    assert (ba["rtt_ms"], ba["data_mbps"], ba["bound_mbps"]) == (9, None, 17)
    samples.pop(1)
    samples[1]["row"]["probe_rate_status"] = "UNKNOWN"
    ab, ba = rows()
    assert ab["rtt_status"] == "MISSING" and ab["rtt_ms"] is None
    assert ab["data_mbps"] is None and ab["bound_mbps"] is None
    assert ba["rtt_ms"] == 9
    samples.clear()
    inputs["offers"].pop("b")
    single, = rows()
    assert single["dst"] is None and single["rtt_status"] == "NOT_APPLICABLE"
    assert single["rate_status"] == "NOT_APPLICABLE"


def test_native_repo_outcomes_require_the_verified_fetch_interval():
    from export_spec295_network import _results

    turn = dict(request_id="r", plan="p", roles={"/rank": "/worker"})
    event = ("NDNSF_DI_PROVIDER_MATERIAL_FETCH requestId=r provider=/worker role=/rank "
             "planDigest=p attemptEpoch=1 kind=material-bundle name=/owner/b1 expectedDigest=h")
    start = event + " status=begin\n"
    end = "".join(event + f" status={s} digest=h bytes=972\n" for s in ("returned", "verified"))
    read = ("NDNSF_NETWORK_TELEMETRY event=large_data_fetch consumerProvider=/worker "
            "producerProvider=/owner forwardingHint=/repo dataName=/owner/b1 "
            "encoded_bytes=1000 elapsed_ms=2 segment_timeouts=1 nacks=0\n")

    def stats(log):
        return network.native_bundle_delivery(log, turn, "/worker", "/repo")

    valid = start + read + end
    data = stats(valid + valid.replace("b1", "b2").replace("elapsed_ms=2", "elapsed_ms=6"))
    assert data == dict(repo="/repo", objects=2, encoded_bytes=2000, fetch_ms=8,
                        fetch_mbps=2, segment_timeouts=2, nacks=0)
    for other in (read + start + end, start + read + read + end,
                  valid + (start + end).replace("b1", "b2"),
                  valid.replace("forwardingHint=/repo", "forwardingHint=/other"),
                  valid.replace("consumerProvider=/worker", "consumerProvider=/other"),
                  valid.replace("producerProvider=/owner", "producerProvider=/other"),
                  valid.replace("dataName=/owner/b1", "dataName=/owner/b11"),
                  valid.replace("elapsed_ms=2", "elapsed_ms=nan")):
        assert stats(other) is None
    with pytest.raises(ValueError, match="REPO_DIGEST"):
        stats(valid.replace("digest=h", "digest=x"))

    graph = dict(sites={}, native_bundle_delivery={"r": {"/worker": data}})
    row, = _results(dict(turns=[turn], scope="mechanism"), graph, {})
    assert json.loads(row["native_bundle_delivery"]) == {"/worker": data}
    assert row["repo_observations"] == ""


@pytest.mark.parametrize("fault", [
    None, "missing", "redraw", "duplicate", "duration", "control", "no-parent", "parent-id"])
def test_video_has_one_parent_label_and_child_path_measurements(fault):
    from export_spec295_network import _paths, _results

    turns = []
    for part, phase in (("umt5", "text/positive"), ("umt5", "text/negative"),
                        ("dit", "denoise/0/positive"), ("dit", "denoise/0/negative"),
                        ("vae", "decode")):
        replay = any(t["component"] == part for t in turns)
        candidate = "sha256:" + hashlib.sha256(part.encode()).hexdigest()
        action = ["PP", [1, 1], candidate, [["a", "cpu", "cpu"], ["b", "cpu", "cpu"]]]
        receipt = dict(action=action, replay=replay, prepared_candidate=candidate,
                       purpose="primary" if part == "dit" else "control")
        if not replay and part == "dit":
            receipt["probability"] = [1, 4]
        inputs = dict(offers={"a": {}, "b": {}}, resources={"a": {}, "b": {}},
                      observations=[], captured_at_ms=7)
        turns.append(dict(phase=phase, component=part, request_id=str(len(turns)),
                          network_inputs=inputs, elapsed_ms=2, selection_to_terminal_ms=1,
                          snapshot_digest="s", receipt=receipt))
    record = dict(environment="toy", purpose="primary", scope="mechanism", focus="dit",
                  video=dict(generationId="video1", elapsedMs=12, steps=1), turns=turns,
                  request_id="2", receipt=turns[2]["receipt"])
    graph = {"sites": {}}
    if fault == "missing":
        turns.pop(1)
    elif fault == "redraw":
        turns[3]["receipt"]["replay"] = False
    elif fault == "duplicate":
        turns[3]["request_id"] = "2"
    elif fault == "duration":
        record["video"]["elapsedMs"] = 6
    elif fault == "control":
        turns[0]["receipt"]["purpose"] = "primary"
    elif fault == "no-parent":
        del record["video"]
    elif fault == "parent-id":
        record["video"]["generationId"] = "3"
    if fault:
        with pytest.raises(ValueError, match="video"):
            list(_results(record, graph, {}))
        return
    result, = _results(record, graph, {})
    assert result["request"] == "video1" and result["elapsed_ms"] == 12
    assert result["decision_request"] == "2" and result["focus"] == "dit"
    assert len(json.loads(result["execution"])) == 5
    paths = list(_paths(record, graph, {}))
    assert len(paths) == 10 and all(not x["layer_counts"] for x in paths)
    assert paths[4]["prepared_candidate"] == turns[2]["receipt"]["action"][2]
    assert paths[4]["request"] == "2" and paths[4]["phase"] == "denoise/0/positive"


def test_post_draw_probes_are_bound_and_never_fill_decision_inputs(tmp_path):
    import export_spec295_network as export

    topo, signature = fixture(tmp_path)
    site = network.site_record(tmp_path, topo, boot="boot", config_digest=signature)
    snap = dict(request_id="r", captured_at_ms=3, provider_roster=["/a", "/b"],
                provider_offers=[dict(provider=p, boot_epoch=1, values={"resources": {}})
                                 for p in ("/a", "/b")], requester_provider_samples=[],
                ineligible_link_observation_count=0, eligible_link_observations=[])
    wire = json.dumps(snap)
    fingerprint = "sha256:" + hashlib.sha256(wire.encode()).hexdigest()
    turn = dict(request_id="r", snapshot_digest=fingerprint, plan="p", roles={"0": "/a", "1": "/b"})
    attempt = dict(attempt_id="run", config={"local": signature}, boots={"local": "boot"},
                   turns=[turn])
    log = "NDNSF_DI_SAMPLING_INPUT requestId=r snapshotJson=" + wire
    marker = "\nNDNSF_DI_SAMPLING_FOLLOWUP requestId=r evidenceJson="
    row = dict(kind="ACTIVE_PROBE_RTT", src_peer="/b", dst_peer="/a", src_boot_epoch=1,
               dst_boot_epoch=1, captured_at_ms=5, expires_at_ms=9, rtt_ms=1, source_digest="id",
               direction_semantics="REQUESTER_RESPONDER_ROUND_TRIP")
    sample = dict(reported_by="/b", source_kind="TARGETED_RESPONSE", row=row)
    event = dict(snapshot=fingerprint, plan="p", prior_rounds=1, started_at_ms=4,
                 finished_at_ms=6, status="RETURNED", observations=[sample],
                 paths=[dict(src="/a", dst="/b", had_rtt=False, had_rate=False, status="REQUESTED")])

    def bind(*events):
        return network.bind_network(attempt, {"local": site},
                                    log + "".join(marker + json.dumps(e) for e in events))

    before, after = bind(), bind(event)
    network.verify_network(after)
    assert before["network"]["request_inputs"] == after["network"]["request_inputs"]
    assert after["turns"][0]["network_inputs"]["observations"] == []
    result, = export._followups(after["network"], {})
    assert (result["src"], result["dst"]) == ("/a", "/b")
    assert json.loads(result["samples"]) == [sample]
    with pytest.raises(ValueError, match="FOLLOWUP_DUPLICATE"):
        bind(event, event)
    for invalid in [dict(plan="wrong"), dict(snapshot="wrong"), dict(prior_rounds=2),
                    dict(started_at_ms=2), dict(status="NO_RESPONSE"), dict(observations=[sample] * 2),
                    dict(observations=[dict(sample, reported_by="/a")]),
                    dict(observations=[dict(sample, row=dict(row, captured_at_ms=3))]),
                    dict(observations=[dict(sample, row=dict(row, direction_semantics="wrong"))]),
                    dict(observations=[dict(sample, row=dict(row, dst_boot_epoch=2))]),
                    dict(observations=[dict(sample, row=dict(row, src_peer="/a", dst_peer="/b"))])]:
        with pytest.raises(ValueError, match="FOLLOWUP"):
            bind(dict(event, **invalid))
    for status in ("EXPIRED", "REJECTED", "NO_RESPONSE"):
        network.verify_network(bind(dict(event, status=status, observations=[])))


def test_partition_inputs_join_across_groups_and_turns_without_relabeling():
    from export_spec295_network import partition_rows

    def row(group, split, *inputs):
        return dict(attempt=group, group=group, split=split, inputs=inputs)

    entries = [row("L5", "val", "x", "y"), row("L1", "train", "x"),
               row("L2", "train", "y"), row("hold", "test", "z", "y"),
               row("independent", "val", "i"), row("blind", "test", "j")]
    rows = {r["group"]: r for r in partition_rows(entries)}
    assert rows["L1"]["unit"] == rows["L2"]["unit"] == rows["L5"]["unit"]
    assert rows["L5"]["split"] == "val" and rows["L5"]["eligible_split"] is None
    assert rows["hold"]["eligible_split"] is None
    assert rows["independent"]["eligible_split"] == "val"
    assert rows["blind"]["eligible_split"] == "test"
    merged = {r["group"]: r for r in partition_rows(entries, {"x": "seed", "i": "seed"})}
    assert merged["independent"]["eligible_split"] is None
    assert rows["L1"]["eligible_split"] == rows["L2"]["eligible_split"] == "train"
    assert rows == {r["group"]: r for r in partition_rows(entries[::-1])}
    with pytest.raises(ValueError, match="group"):
        list(partition_rows(entries + [row("L1", "test", "new")]))
    with pytest.raises(ValueError, match="input"):
        list(partition_rows([row("unbound", "train")]))


def test_text_profiles_pair_roles_within_an_input_family(tmp_path):
    from run_spec295_hybrid_minindn_tiger import make_adaptive_profile

    def tokens(name, family):
        root = tmp_path / name
        path = make_adaptive_profile(root, name, 2, 16, {}, root / "topo.conf",
                                     input_family=family)
        return [turn["input_tokens"] for turn in json.loads(path.read_text())["fixture"]["turns"]]

    assert tokens("a", "L4-B") == tokens("b", "L4-B")
    assert tokens("c", "L5-B") != tokens("d", "L4-B")
