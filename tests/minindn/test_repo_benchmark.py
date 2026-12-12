"""Opt-in 1 Gbps MiniNDN NDNSF-Repo throughput gate.

Run ``ndnsf-di cluster benchmark-repo`` on a deployment whose topology uses
one-way ``bw=1000`` links, then point this test at the resulting evidence
directory. The evidence comes from a complete 500 MB write-read run and
includes the deployment's topology commitment. The test only reads that
evidence and skips by default.
"""

from __future__ import annotations

import hashlib
import json
import math
import os
from pathlib import Path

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


def _check_topology(config: dict) -> None:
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
        assert len(speeds) == 1 and float(speeds[0]) == 1000, "expected 1 Gbps links"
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


@pytest.fixture(scope="module")
def benchmark_rows() -> list[dict]:
    evidence = os.environ.get("NDNSF_REPO_BENCHMARK_EVIDENCE")
    if not evidence:
        pytest.skip("set NDNSF_REPO_BENCHMARK_EVIDENCE to a benchmark evidence directory")
    directory = Path(evidence)
    _check_topology(json.loads((directory / "configuration.json").read_text()))
    stats = directory / "repo-file-statistics.jsonl"
    return [json.loads(line) for line in stats.read_text().splitlines() if line.strip()]


def test_repo_benchmark_default_profile(benchmark_rows: list[dict]) -> None:
    """Keep an explicitly tuned run distinguishable from the default fixture."""
    bootstrap = _phase_row(benchmark_rows, "bootstrap")
    write = _phase_row(benchmark_rows, "publication-total")
    read = _phase_row(benchmark_rows, "retrieval-total")
    complete = _phase_row(benchmark_rows, "complete")
    assert complete["sha256"] == "78368e90250b5865c0e7ca1fa7d922bcea90ad0ae85a65f30d10610733abbb6d"
    assert bootstrap["authentication"] == complete["authentication"] == "manifest"
    assert bootstrap["explicitSigningCertificate"] is False
    assert bootstrap["keyAlgorithm"] in ("ECDSA", "RSA") and bootstrap["signingCertificate"]
    assert bootstrap["contentSegmentBytes"] == complete["contentSegmentBytes"] == 7000
    assert write["publicationMaxActiveCommits"] == 3 and write["sourceGroupLimit"] == 2048
    assert write["compactManifestInsert"] is False and write["publicationIncludesReadback"] is False
    assert read["readMaxGroups"] == 1 and read["manifestReadWindowPerGroup"] == 0
    assert read["targetedOwnerClaims"] is False
    assert bootstrap["endMonotonicNs"] <= write["startMonotonicNs"]
    assert write["endMonotonicNs"] <= read["startMonotonicNs"]
    assert write["groups"] == complete["groups"] == math.ceil(PAYLOAD_BYTES / (7000 * 2048))


@pytest.mark.parametrize(("phase", "minimum"), [
    pytest.param("publication-total", WRITE_MBPS_MIN, id="write"),
    pytest.param("retrieval-total", READ_MBPS_MIN, id="read"),
])
def test_repo_benchmark_meets_1gbps_read_and_write_gate(
    benchmark_rows: list[dict], phase: str, minimum: float,
) -> None:
    rows = benchmark_rows
    complete = _phase_row(rows, "complete")
    assert complete["pass"] is True and complete["stagedPhase"] == "write-read"
    assert complete["fileBytes"] == PAYLOAD_BYTES
    total = _phase_row(rows, phase)
    _check_groups(rows, total, complete["groups"])
    speed = _throughput_mbps(total, complete)
    assert speed >= minimum, f"Repo {phase} {speed:.1f} Mbps < {minimum} Mbps"
