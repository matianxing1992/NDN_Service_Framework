"""Opt-in 1 Gbps MiniNDN NDNSF-Repo throughput gate.

Run ``ndnsf-di cluster benchmark-repo`` on a deployment whose topology uses
one-way ``bw=1000`` links, then point this test at the resulting evidence
directory. Use a complete 500 MB write-read run, or set the variable to the
write directory and NDNSF_REPO_BENCHMARK_READ_EVIDENCE to the subsequent
read directory on the same host after restarting the Repo. The test only
reads evidence and skips by default.

For the six-rate probe comparison, NDNSF_PROBE_REPO_CALIBRATION points to
a JSON file with "short-train", "warmed-train" and "write" evidence directories
and a "reads" map from decimal Mbps strings to independent read directories.
Use pytest -s to see payload rates, sample coverage and signed relative errors.

For an installed two-turn TP-2 cold/warm run set NDNSF_DI_STORED_READ_EVIDENCE
to the timed boot directory. Both ranks must offer the alternate cold role.
"""

from __future__ import annotations

import hashlib
import json
import math
import os
from pathlib import Path
from statistics import median

import pytest


BITS_PER_BYTE = 8
MEGABIT = 1_000_000
PAYLOAD_BYTES = 500_000_000
READ_MBPS_MIN = 400.0
WRITE_MBPS_MIN = 400.0


def _phase_row(rows: list[dict[str, object]], phase: str) -> dict[str, object]:
    matches = [row for row in rows if row.get("phase") == phase]
    assert len(matches) == 1, f"expected one {phase} row, got {len(matches)}"
    return matches[0]


def _throughput_mbps(row: dict[str, object], complete: dict[str, object]) -> float:
    assert row["payloadBytes"] == PAYLOAD_BYTES
    assert row["sha256"] == complete["sha256"]
    assert row["wireBytes"] == complete["wireBytes"] >= PAYLOAD_BYTES
    start, end = row["startMonotonicNs"], row["endMonotonicNs"]
    assert complete["startMonotonicNs"] <= start < end <= complete["endMonotonicNs"]
    seconds = (end - start) / 1_000_000_000
    assert math.isclose(seconds, row["wallSeconds"], rel_tol=0, abs_tol=1e-9)
    return PAYLOAD_BYTES * BITS_PER_BYTE / MEGABIT / seconds


def _check_topology(config: dict, rate: int = 1000) -> None:
    platform = config["platform"]
    assert platform["kind"] == "minindn"
    topology = Path(platform["topology"]).read_bytes()
    assert platform["topology_sha256"] == "sha256:" + hashlib.sha256(topology).hexdigest()
    links = []
    section = ""
    for line in topology.decode("utf-8").splitlines():
        line = line.partition("#")[0].strip()
        if line.startswith("["):
            section = line
        elif section == "[links]" and line:
            links.append(line.split()[1:])
    assert links, "topology has no links"
    for options in links:
        speeds = [option.partition("=")[2] for option in options if option.startswith("bw=")]
        assert len(speeds) == 1 and float(speeds[0]) == rate, f"expected {rate} Mbps links"
    hosts = {node["id"]: node["host"] for node in config["nodes"]}
    requester, = (a for a in config["actors"] if a["kind"] == "requester")
    target = config["requester"]["model_input"]["repo_target"]
    repo, = (a for a in config["actors"]
             if a["kind"] == "repo" and a["identity"] == target["provider_identity"])
    assert hosts[requester["node"]] != hosts[repo["node"]], "expected a remote Repo"


def _check_groups(rows: list[dict], total: dict, count: int) -> None:
    writing = total["phase"] == "publication-total"
    phase, detail = ("publication", "publication-commit") if writing else (
        "retrieval", "retrieval-fetch")
    groups = [row for row in rows if row["phase"] == phase]
    operations = [row for row in rows if row["phase"] == detail]
    # Commits may finish out of order. Each one still belongs to exactly one group.
    assert 0 < count == len(groups) == len(operations)
    for events in (groups, operations):
        events.sort(key=lambda row: row["group"])
        assert [row["group"] for row in events] == list(range(count))
        for row in events:
            assert (total["startMonotonicNs"] <= row["startMonotonicNs"] <
                    row["endMonotonicNs"] <= total["endMonotonicNs"]), (detail, row["group"])
    for group, operation in zip(groups, operations):
        assert group["authentication"] == "manifest"
        assert 0 < group["payloadBytes"] <= group["wireBytes"]
        if writing:
            assert group["status"] == operation["status"] == "COMMITTED_MANIFEST_VERIFIED"
            assert group["certificateSignedPackets"] == 1
            for field in ("objectName", "originalWireSha256", "payloadBytes", "wireBytes"):
                assert group[field] == operation[field]
        else:
            assert group["status"] == "VERIFIED"
    for field in ("payloadBytes", "wireBytes"):
        assert sum(row[field] for row in groups) == total[field]


def _rows(directory: Path, filename: str) -> list[dict]:
    return [json.loads(line) for line in (directory / filename).read_text().splitlines() if line]


def _repo_pid(directory: Path, rows: list[dict]) -> int:
    samples = _rows(directory, "repo-file-process-statistics.jsonl")
    assert samples[0]["boundary"] == "before-requester"
    assert samples[-1]["boundary"] == "after-requester"
    assert samples[0]["monotonicNs"] <= _phase_row(rows, "bootstrap")["startMonotonicNs"]
    assert samples[-1]["monotonicNs"] >= _phase_row(rows, "complete")["endMonotonicNs"]
    pid, = {sample["actors"]["repo"]["pid"] for sample in samples}
    assert type(pid) is int and pid > 1
    return pid


@pytest.fixture(scope="module")
def benchmark_rows() -> tuple[list[dict], list[dict]]:
    evidence = os.environ.get("NDNSF_REPO_BENCHMARK_EVIDENCE")
    read = os.environ.get("NDNSF_REPO_BENCHMARK_READ_EVIDENCE")
    if not evidence:
        assert not read, "a staged read requires its write evidence"
        pytest.skip("set NDNSF_REPO_BENCHMARK_EVIDENCE to a benchmark evidence directory")
    directory = Path(evidence)
    config = json.loads((directory / "configuration.json").read_text())
    _check_topology(config)
    writer = _rows(directory, "repo-file-statistics.jsonl")
    if not read:
        return writer, writer
    other = Path(read)
    config_read = json.loads((other / "configuration.json").read_text())
    # The installed launcher may give the two deployments distinct IDs.
    for frozen in (config, config_read):
        frozen.pop("deployment_id")
    assert config == config_read, "restart changed the deployment or Repo root"
    reader = _rows(other, "repo-file-statistics.jsonl")
    assert _repo_pid(directory, writer) != _repo_pid(other, reader), "expected a restarted Repo"
    return writer, reader


def test_repo_benchmark_default_profile(benchmark_rows: tuple[list[dict], list[dict]]) -> None:
    """Keep an explicitly tuned run distinguishable from the default fixture."""
    _check_default_profile(*benchmark_rows)


def _check_default_profile(writer: list[dict], reader: list[dict]) -> None:
    write = _phase_row(writer, "publication-total")
    read = _phase_row(reader, "retrieval-total")
    for rows, total in ((writer, write), (reader, read)):
        bootstrap = _phase_row(rows, "bootstrap")
        complete = _phase_row(rows, "complete")
        assert complete["sha256"] == "78368e90250b5865c0e7ca1fa7d922bcea90ad0ae85a65f30d10610733abbb6d"
        assert bootstrap["authentication"] == complete["authentication"] == "manifest"
        assert bootstrap["explicitSigningCertificate"] is False
        assert bootstrap["keyAlgorithm"] in ("ECDSA", "RSA") and bootstrap["signingCertificate"]
        assert bootstrap["contentSegmentBytes"] == complete["contentSegmentBytes"] == 7000
        assert write["groups"] == complete["groups"] == math.ceil(PAYLOAD_BYTES / (7000 * 3840))
        assert bootstrap["endMonotonicNs"] <= total["startMonotonicNs"]
    if writer is not reader:
        assert write["wireBytes"] == read["wireBytes"]
        for field in ("keyAlgorithm", "signingCertificate"):
            assert _phase_row(writer, "bootstrap")[field] == _phase_row(reader, "bootstrap")[field]
        assert _phase_row(writer, "complete")["endMonotonicNs"] <= (
            _phase_row(reader, "bootstrap")["startMonotonicNs"])
        # A new publication of identical payload bytes has different signed original packets.
        reference = _phase_row(writer, "reference")
        assert reference["status"] == "REFERENCE_WRITTEN" and reference["groups"] == write["groups"]
        for rows, phase in ((writer, "publication"), (reader, "retrieval")):
            groups = sorted((r for r in rows if r["phase"] == phase), key=lambda r: r["group"])
            hashes = [group["originalWireSha256"] for group in groups]
            assert all(len(value) == 64 for value in hashes)
            assert hashlib.sha256("".join(hashes).encode()).hexdigest() == reference["orderedWireSha256"]
    for group in (r for r in writer if r["phase"] == "publication"):
        assert 0 < group["packets"] <= 3840
        assert group["packets"] == math.ceil(group["payloadBytes"] / 7000)
        assert 0 < group["minimumWireBytes"] <= group["maximumWireBytes"] <= 8800
    assert write["publicationMaxActiveCommits"] == 5 and write["sourceGroupLimit"] == 3840
    assert write["compactManifestInsert"] is True and write["publicationIncludesReadback"] is False
    assert read["readMaxGroups"] == 4 and read["manifestReadWindowPerGroup"] == 16
    assert read["targetedOwnerClaims"] is True
    assert write["endMonotonicNs"] <= read["startMonotonicNs"]


@pytest.mark.parametrize(("phase", "minimum"), [
    pytest.param("publication-total", WRITE_MBPS_MIN, id="write"),
    pytest.param("retrieval-total", READ_MBPS_MIN, id="read"),
])
def test_repo_benchmark_meets_1gbps_read_and_write_gate(
    benchmark_rows: tuple[list[dict], list[dict]], phase: str, minimum: float,
) -> None:
    writer, reader = benchmark_rows
    rows, mode = (writer, "write") if phase == "publication-total" else (reader, "read")
    if writer is reader:
        mode = "write-read"
    complete = _phase_row(rows, "complete")
    assert complete["pass"] is True and complete["stagedPhase"] == mode
    assert complete["fileBytes"] == PAYLOAD_BYTES
    total = _phase_row(rows, phase)
    _check_groups(rows, total, complete["groups"])
    speed = _throughput_mbps(total, complete)
    assert speed >= minimum, f"Repo {phase} {speed:.1f} Mbps < {minimum} Mbps"


def _check_egress(qdiscs: list[dict], rate: int) -> None:
    root, = (q for q in qdiscs if q.get("root"))
    assert root["kind"] == "netem" and root["handle"] == "7:"
    options = root["options"]
    assert options["limit"] == 4096 and options["rate"]["rate"] * 8 == rate * 1_000_000
    # tc may round the 50 us delay down by one microsecond.
    assert abs(options["delay"]["delay"] * 1e6 - 50) < 2
    assert options["delay"]["jitter"] == 0 and not options.get("loss")


def _probe_samples(directory: Path, mode: str, rates: set[int]) -> dict[int, list[float]]:
    cleanup = json.loads((directory / "cleanup.json").read_bytes())
    assert cleanup["network_stopped"] and not cleanup["errors"]
    assert cleanup["processes"] and all(p["returncode"] == 0 for p in cleanup["processes"])
    matrix = json.loads((directory / "matrix.json").read_bytes())
    assert matrix["control"] == mode
    count = 4 if mode == "short-train" else 16
    samples = {}
    for cell in matrix["cells"]:
        rate = cell["bandwidth_mbps"]
        assert rate in rates and rate not in samples
        root = directory / Path(cell["path"]).name
        for node in ("ps", "po", "pc-ps", "pc-po"):
            _check_egress(json.loads((root / (node + "-link.json")).read_bytes())["qdisc"], rate)
        result = json.loads((root / "native-result.json").read_bytes())
        assert result == cell["native_result"] and result["expected_bandwidth_mbps"] == rate
        # Exclude the first train. Keep missing samples in the denominator.
        assert [r["round"] for r in result["records"]] == [2, 3, 4, 5, 6]
        samples[rate] = []
        for record in result["records"]:
            rtt, train = record["response"]["observations"]
            assert rtt["kind"] == "active_probe_rtt" and train["kind"] == "active_probe_goodput"
            assert rtt["target_signature_validated"] and train["target_signature_validated"]
            assert train["train_complete"]
            assert train["sent_segments"] == train["received_segments"] == count
            value = record["goodput_mbps"]
            if record["status"] == "UNKNOWN":
                assert value is None
            else:
                assert record["status"] == "MEASURED_GOODPUT" and math.isfinite(value) and value > 0
                samples[rate].append(value)
        assert math.isclose(result["unknown_fraction"], 1 - len(samples[rate]) / 5)
    assert samples.keys() == rates
    return samples


def _calibration_phase(directory: Path, rate: int, phase: str, frozen: dict) -> tuple[list[dict], int, float]:
    config = json.loads((directory / "configuration.json").read_bytes())
    _check_topology(config, rate)
    assert {k: v for k, v in config.items() if k not in ("deployment_id", "platform")} == frozen
    operation = json.loads((directory / "operation.json").read_bytes())
    assert operation["status"] == "STOPPED" and operation["execution"] == "REPO_BENCHMARK_COMPLETE"
    assert operation["cleanup"] and all(not c["forced"] for c in operation["cleanup"])
    links = json.loads((directory / "egress-initial.json").read_bytes())["interfaces"]
    targets = config["platform"]["egress"]
    assert len(links) == len(targets)
    directions = set()
    for link in links:
        target = link["target"]
        assert target in targets and target["mbps"] == rate and target["loss_percent"] == 0
        assert link["source"] == target["from"]
        directions.add((target["from"], target["to"]))
        _check_egress(link["qdiscs"], rate)
    hosts = {n["id"]: n["host"] for n in config["nodes"]}
    endpoints = {hosts[actor["node"]] for actor in config["actors"]
                 if actor["kind"] in ("requester", "repo")}
    assert len(endpoints) == 2
    routers = [{v for u, v in directions if u == host and (v, u) in directions}
               for host in endpoints]
    assert routers[0] == routers[1] and len(routers[0]) == 1
    rows = _rows(directory, "repo-file-statistics.jsonl")
    complete = _phase_row(rows, "complete")
    assert complete["pass"] is True and complete["stagedPhase"] == phase
    total = _phase_row(rows, "publication-total" if phase == "write" else "retrieval-total")
    _check_groups(rows, total, complete["groups"])
    return rows, _repo_pid(directory, rows), _throughput_mbps(total, complete)


def test_probe_estimates_against_restarted_repo() -> None:
    """Validate matched measurements independently of the estimator's accuracy."""
    path = os.getenv("NDNSF_PROBE_REPO_CALIBRATION")
    if not path:
        pytest.skip("set NDNSF_PROBE_REPO_CALIBRATION to the comparison inputs")
    inputs = json.loads(Path(path).read_bytes())
    rates = {10, 50, 100, 400, 500, 1000}
    assert set(inputs["reads"]) == {str(rate) for rate in rates}
    tools = [json.loads((Path(inputs[mode]) / "candidate-tools.json").read_bytes())
             for mode in ("short-train", "warmed-train")]
    for binary in ("DI_NetworkProbeCalibration", "App_ServiceController"):
        assert tools[0][binary]["sha256"] == tools[1][binary]["sha256"]
    samples = {mode: _probe_samples(Path(inputs[mode]), mode, rates)
               for mode in ("short-train", "warmed-train")}
    source = Path(inputs["write"])
    config = json.loads((source / "configuration.json").read_bytes())
    frozen = {k: v for k, v in config.items() if k not in ("deployment_id", "platform")}
    writer, pid, _ = _calibration_phase(source, 1000, "write", frozen)
    pids = {pid}
    for rate in sorted(rates):
        directory = Path(inputs["reads"][str(rate)])
        reader, pid, measured = _calibration_phase(directory, rate, "read", frozen)
        _check_default_profile(writer, reader)
        assert pid not in pids
        pids.add(pid)
        for mode, cells in samples.items():
            valid = cells[rate]
            estimate = median(valid) if valid else None
            print(json.dumps({"profile": mode, "configured_mbps": rate, "read_mbps": measured,
                              "valid": len(valid), "attempts": 5, "median_mbps": estimate,
                              "relative_error": estimate / measured - 1 if valid else None}))


def test_stored_model_verified_read_history() -> None:
    """Check a timed cold run and its next selection against the receiver logs."""
    location = os.environ.get("NDNSF_DI_STORED_READ_EVIDENCE")
    if not location:
        pytest.skip("set NDNSF_DI_STORED_READ_EVIDENCE to the cluster boot directory")
    folder = Path(location)
    config = json.loads((folder / "configuration.json").read_bytes())
    source = config["requester"]["model_input"]["repo_target"]["provider_identity"]
    providers = {a["identity"] for a in config["actors"] if a["kind"] == "provider"}
    assert source not in providers
    first, second = _rows(folder, "requester-statistics.jsonl")
    assert first["requestId"] != second["requestId"]
    user_log = (folder / "requester.log").read_text().splitlines()
    reads = []
    cold_objects = {provider: {} for provider in providers}
    for log in folder.glob("provider-*.log"):
        selected = None
        for line in log.read_text().splitlines():
            if " event=EXCLUSIVE_ACK_SELECTED " in line:
                selected = line.split(" requestId=", 1)[1].split()[0]
            if (selected == first["requestId"] and
                    " NDNSF_NETWORK_TELEMETRY event=large_data_fetch " in line):
                fields = dict(v.split("=", 1) for v in line.split() if "=" in v)
                if fields.get("forwardingHint") == source:
                    objects = cold_objects[fields["consumerProvider"]]
                    name, size = fields["dataName"], int(fields["encoded_bytes"])
                    assert size > 0 and objects.setdefault(name, size) == size
            if " NDNSF_VERIFIED_FETCH " in line:
                fields = dict(v.split("=", 1) for v in line.split() if "=" in v)
                assert fields["source"] == source and fields["receiver"] in providers
                if fields["requestId"] == first["requestId"]:
                    reads.append(fields)
    assert reads, "first request did not confirm any assembly reads"
    matched = set()
    for request in (first, second):
        assert request["status"] == "executed" and request["leaseDrainConfirmed"]
        lines = [line for line in user_log if "requestId=" + request["requestId"] + " " in line]
        snap, = (line for line in lines if "PLACEMENT_OBSERVATION_SNAPSHOT " in line)
        assert "status=accepted" in snap
        decision_line, = (line for line in lines if "PLACEMENT_DECISION " in line)
        decision = json.loads(decision_line.split("decisionJson=", 1)[1])
        assert decision["status"] == "SCORED", decision["fallback_reason"]
        assert decision["score_mode"] == "request-cost-v2"
        assert "snapshotDigest=" + decision["snapshot_digest"] + " " in snap
        costs = decision["role_costs"]
        assert len(costs) == 2 and {r["provider"] for r in costs} == providers
        if request is first:
            assert all(r["residency_tier"] == "COLD" and r["missing_verified_bytes"] > 0
                       and r["repo_rate_source"] == "UNKNOWN" and r["repo_read_ms"] is None
                       for r in costs)
            # The offer counts each immutable object once, even if the
            # deployment reads the same business manifest repeatedly.
            for role in costs:
                assert role["missing_verified_bytes"] == sum(
                    cold_objects[role["provider"]].values())
        else:
            assert all(r["residency_tier"] == "EXACT_LOADED" and r.get("repo_read_ms") is None
                       for r in costs)

        def field(name):
            return json.JSONDecoder().raw_decode(snap.split(" " + name + "=", 1)[1])[0]

        assert set(field("providerRoster")) == providers
        entries = field("repoPathRows")
        assert entries
        for wrapper in entries:
            row = wrapper["row"]
            observer = wrapper["reported_by"]
            assert observer in providers and wrapper["source_kind"] == "TARGETED_RESPONSE"
            assert any("PLACEMENT_PROBE_GRANT " in line and "status=accepted" in line and
                       f"observer={observer} target={source} " in line for line in lines)
            if row["kind"] == "ACTIVE_PROBE_RTT":
                assert row["src_peer"] == observer and row["dst_peer"] == source
                continue
            assert row["src_peer"] == source and row["dst_peer"] == observer
            if row["kind"] == "ACTIVE_PROBE_GOODPUT":
                assert row["probe_complete"] and row["probe_profile_validated"]
                assert row["probe_signature_valid"] and len(row["probe_rtt_ms"]) == 4
                continue
            assert row["kind"] == "DATA_FETCH" and request is second
            prior = [r for r in reads if r["receiver"] == observer]
            assert prior and row["object_count"] == len(prior)
            assert {r["sourceBoot"] for r in prior} == {row["src_boot_epoch"]}
            assert field("checkedAtMs") - 30000 < row["captured_at_ms"] <= field("checkedAtMs")
            total = sum(int(r["encoded_bytes"]) for r in prior)
            assert row["encoded_bytes"] == total
            tail = total - int(prior[0]["first_bytes"])
            span = sum(float(r["delivery_ms"]) for r in prior) - float(prior[0]["first_ms"])
            assert row["tail_bytes"] == tail and span > 0
            assert math.isclose(row["tail_ms"], span, rel_tol=1e-4, abs_tol=0.01)
            assert math.isclose(row["goodput_mbps"], 0.008 * tail / span, rel_tol=1e-3)
            assert observer not in matched
            matched.add(observer)
    assert matched == providers, "incomplete verified read coverage"


def test_paired_refresh_on_installed_deployment() -> None:
    """Bind maintenance telemetry to authorized edges of the executed request."""
    location = os.environ.get("NDNSF_DI_PAIRED_REFRESH_EVIDENCE")
    if not location:
        pytest.skip("set NDNSF_DI_PAIRED_REFRESH_EVIDENCE to the cluster boot directory")
    folder = Path(location)
    config = json.loads((folder / "configuration.json").read_bytes())
    assert config["requester"]["request"]["probe_refresh"] == "paired-short"
    repo = config["requester"]["model_input"]["repo_target"]["provider_identity"]
    providers = {a["identity"] for a in config["actors"] if a["kind"] == "provider"}
    first, second = _rows(folder, "requester-statistics.jsonl")
    assert all(r["status"] == "executed" and r["leaseDrainConfirmed"] for r in (first, second))
    grants, sent, completed, samples = set(), {}, set(), {}
    active = None
    drained = set()
    for line in (folder / "requester.log").read_text().splitlines():
        if "NDNSF_DI_" not in line:
            continue
        fields = dict(v.split("=", 1) for v in line.split() if "=" in v)
        if " NDNSF_DI_NATIVE_CORE_TIMER " in line:
            active = fields["requestId"]
        elif " NDNSF_DI_EXECUTION_LEASE_DRAINED " in line:
            drained.add(fields["requestId"])
        elif " NDNSF_DI_NATIVE_PLACEMENT_PROBE_GRANT " in line:
            if fields["status"] == "accepted":
                grants.add((fields["requestId"], fields["observer"], fields["target"], fields["scope"]))
        elif " NDNSF_DI_NATIVE_PLACEMENT_REFRESH_DISPATCH " in line:
            request, observer = fields["requestId"], fields["observer"]
            assert request == active and observer in providers and request not in drained
            edge, = json.loads(fields["goodputEdges"])
            peer = edge["src_provider"]
            assert edge["dst_provider"] == observer
            assert json.loads(fields["rttPairs"]) == [
                {"src_provider": observer, "dst_provider": peer}]
            assert peer in providers - {observer} or (peer == repo and request == first["requestId"])
            assert (request, observer, peer, fields["scopeDigest"]) in grants
            nonce = fields["intentNonce"]
            assert nonce not in sent and nonce.startswith("refresh1.")
            sent[nonce] = (request, observer, peer, float(line.split()[0]))
        elif " NDNSF_DI_PROBE_REFRESH " in line and fields.get("kind") == "paired-short":
            nonce = fields["nonce"]
            if fields["status"] == "unavailable":
                continue
            request, observer, peer, started = sent[nonce]
            assert nonce not in completed
            completed.add(nonce)
            assert fields["observer"] == observer and fields["peer"] == peer
            sample = json.loads(fields["sample"])
            assert sample["rtt_ms"] > 0 and sample["wire_bytes"] > 0
            gaps = sample["probe_data_arrival_gaps_ms"]
            sends = sample["probe_source_send_gaps_ms"]
            assert len(gaps) == 3 and len(sends) == 2
            rate = sample["probe_train_goodput_mbps"]
            if sample["probe_rate_status"] == "UNKNOWN":
                assert rate is None and sample["probe_rate_reason"]
            else:
                assert sample["probe_rate_status"] == "MEASURED_GOODPUT"
                assert sample["probe_source_timing_validated"]
                assert min(gaps[:2]) >= 0.01 and max(gaps[:2]) <= 2 * min(gaps[:2])
                assert sum(sends) <= 0.2 * sum(gaps[:2])
                assert math.isclose(rate, 32.768 / sum(gaps[:2]), rel_tol=1e-6)
            samples.setdefault((request, observer, peer), []).append(started)
    assert drained == {first["requestId"], second["requestId"]}
    for observer in providers:
        for peer in (providers | {repo}) - {observer}:
            times = samples.get((first["requestId"], observer, peer), [])
            assert len(times) >= 2, (observer, peer, times)
            period = median(b - a for a, b in zip(times, times[1:]))
            print(observer, peer, len(times), period)
            # This gate is for the 1 Gbps reference star with one or two receivers.
            if len(providers) <= 2:
                assert 2.4 <= period <= 3.6
    print("dispatches", len(sent), "complete pairs", len(completed))


def test_stored_model_after_provider_restart() -> None:
    """Check the predicted cold/warm distinction against actual material access."""
    previous = os.environ.get("NDNSF_DI_STORED_COLD_EVIDENCE")
    restart = os.environ.get("NDNSF_DI_STORED_RESTART_EVIDENCE")
    if not previous or not restart:
        pytest.skip("set the stored cold and restart evidence directories")
    first_boot, next_boot = Path(previous), Path(restart)
    config = json.loads((first_boot / "configuration.json").read_bytes())
    assert config == json.loads((next_boot / "configuration.json").read_bytes())
    repo = config["requester"]["model_input"]["repo_target"]["provider_identity"]
    provider, = [a["identity"] for a in config["actors"] if a["kind"] == "provider"]
    baseline, _ = _rows(first_boot, "provider-0-statistics.jsonl")
    loaded, reused = _rows(next_boot, "provider-0-statistics.jsonl")
    assert baseline["providerBootId"] != loaded["providerBootId"] == reused["providerBootId"]
    assert baseline["role"] == loaded["role"] == reused["role"]
    assert all(row["provider"] == provider and row["completionAdmitted"]
               for row in (baseline, loaded, reused))
    log = (next_boot / "provider-0.log").read_text()
    assert " NDNSF_VERIFIED_FETCH " in (first_boot / "provider-0.log").read_text()
    assert " NDNSF_VERIFIED_FETCH " not in log
    assert any(" phase=CACHE_HIT " in line and f"requestId={loaded['requestId']} " in line
               for line in log.splitlines())
    actual = []
    for line in log.splitlines():
        if " NDNSF_NETWORK_TELEMETRY event=large_data_fetch " in line:
            fields = dict(v.split("=", 1) for v in line.split() if "=" in v)
            if fields.get("forwardingHint") == repo:
                actual.append(fields["dataName"].split("/object/")[1].split("/")[0])
    assert actual == ["business-manifest", "tokenizer"] * 2
    lines = (next_boot / "requester.log").read_text().splitlines()
    for row, tier in ((loaded, "ASSEMBLED"), (reused, "EXACT_LOADED")):
        records = [l for l in lines if f"requestId={row['requestId']} " in l]
        placement, = (l for l in records if "PLACEMENT_DECISION " in l)
        decision = json.loads(placement.split("decisionJson=", 1)[1])
        assert decision["status"] == "SCORED"
        cost, = decision["role_costs"]
        assert cost["provider"] == provider and cost["residency_tier"] == tier
        assert not cost.get("missing_verified_bytes") and cost.get("repo_read_ms") is None
        assert not any(f"target={repo} " in l and "PROBE_GRANT_DISPATCH " in l for l in records)


def test_shared_source_after_repo_interruption() -> None:
    """Check a single cold receiver across an interrupted download and a fresh cold/warm boot."""
    location = os.environ.get("NDNSF_DI_REPO_RECOVERY_EVIDENCE")
    if not location:
        pytest.skip("set NDNSF_DI_REPO_RECOVERY_EVIDENCE to a JSON file with pause and boot paths")
    record = json.loads(Path(location).read_text())
    first, second = (Path(record[key]) for key in ("interrupted", "restored"))
    pause = record["pause"]
    assert pause["boot"] == first.name != second.name and pause["stopped"]
    assert pause["stop"] < pause["resume"]
    configs = []
    for folder in (first, second):
        operation = json.loads((folder / "operation.json").read_text())
        assert operation["boot_id"] == folder.name
        repo, = (r for r in operation["launches"] if r["kind"] == "repo")
        if folder == first:
            assert repo["proof"]["pid"] == pause["pid"]
        for owner in (operation, operation["facility"]):
            assert owner["cleanup"] and all(not r["forced"] and r["status"] == "ZERO"
                                            for r in owner["cleanup"])
        config = json.loads((folder / "configuration.json").read_text())
        configs.append(config)
    for key in ("model", "platform", "network", "release"):
        assert configs[0][key] == configs[1][key]
    for key in ("model_input", "request", "catalog"):
        assert configs[0]["requester"][key] == configs[1]["requester"][key]
    assert configs[0]["requester"]["turns"][0] == configs[1]["requester"]["turns"][0]

    failed, = _rows(first, "requester-statistics.jsonl")
    cold, warm = _rows(second, "requester-statistics.jsonl")
    assert failed["status"] == "failed" and not failed["responseStatus"] and failed["error"]
    for row in (cold, warm):
        assert row["status"] == "executed" and row["responseStatus"] and row["leaseDrainConfirmed"]
    assert len({r["requestId"] for r in (failed, cold, warm)}) == 3

    def events(folder, request, name):
        field = "requestId" if name == "READY" else "session"
        for line in (folder / "provider-0.log").read_text().splitlines():
            if f" NDNSF_DI_SHARED_MODEL_{name} " in line:
                fields = dict(v.split("=", 1) for v in line.split() if "=" in v)
                if fields[field] == request["requestId"]:
                    yield fields

    def objects(folder, request, name):
        items = {}
        for fields in events(folder, request, name):
            key, size = fields["digest"], int(fields["bytes"])
            assert size > 0 and (name != "VERIFIED" or key not in items)
            assert items.setdefault(key, size) == size
        return items

    partial = objects(first, failed, "VERIFIED")
    assert len(partial) >= pause["objects"] > 0
    assert not list(events(first, failed, "READY")) and not objects(first, failed, "READ")
    interrupted = (first / "provider-0.log").read_text()
    assert "stage=RUNNER_READY" not in interrupted
    assert "DI_SHARED_MODEL_DOWNLOAD_FAILED" in interrupted
    assert any("NDNSF_DI_PROBE_REFRESH " in line and "status=unavailable " in line
               and pause["stop"] < float(line.split()[0]) * 1e9 < pause["resume"]
               for line in (first / "requester.log").read_text().splitlines())
    acquired = objects(second, cold, "VERIFIED")
    assert partial.items() < acquired.items()
    assert acquired == objects(second, cold, "READ")
    ready, = events(second, cold, "READY")
    assert int(ready["verifiedBytes"]) == sum(acquired.values())
    reused, = events(second, warm, "READY")
    assert int(reused["verifiedBytes"]) == 0 and not objects(second, warm, "VERIFIED")
    for folder, request in ((first, failed), (second, cold), (second, warm)):
        decision, = (json.loads(line.split("decisionJson=", 1)[1])
                     for line in (folder / "requester.log").read_text().splitlines()
                     if "PLACEMENT_DECISION " in line and f"requestId={request['requestId']} " in line)
        assert decision["status"] == "SCORED"
        cost, = decision["role_costs"]
        assert cost.get("repo_read_ms") is None
        if request is warm:
            assert cost["residency_tier"] == "EXACT_LOADED" and not cost.get("missing_verified_bytes")
        else:
            assert cost["residency_tier"] == "COLD" and cost["repo_rate_source"] == "UNKNOWN"
            assert cost["missing_verified_bytes"] == sum(acquired.values())
