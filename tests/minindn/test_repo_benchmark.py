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
