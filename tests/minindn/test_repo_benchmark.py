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


def _check_topology(evidence: Path) -> None:
    platform = json.loads((evidence / "configuration.json").read_text())["platform"]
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


@pytest.mark.parametrize(("phase", "minimum"), [
    pytest.param("publication-total", WRITE_MBPS_MIN, id="write"),
    pytest.param("retrieval-total", READ_MBPS_MIN, id="read"),
])
def test_repo_benchmark_meets_1gbps_read_and_write_gate(phase: str, minimum: float) -> None:
    evidence = os.environ.get("NDNSF_REPO_BENCHMARK_EVIDENCE")
    if not evidence:
        pytest.skip("set NDNSF_REPO_BENCHMARK_EVIDENCE to a benchmark evidence directory")
    directory = Path(evidence)
    _check_topology(directory)
    stats = directory / "repo-file-statistics.jsonl"
    rows = [json.loads(line) for line in stats.read_text().splitlines() if line.strip()]
    complete = _phase_row(rows, "complete")
    assert complete["pass"] is True and complete["stagedPhase"] == "write-read"
    assert complete["fileBytes"] == PAYLOAD_BYTES
    speed = _throughput_mbps(_phase_row(rows, phase), complete)
    assert speed >= minimum, f"Repo {phase} {speed:.1f} Mbps < {minimum} Mbps"
