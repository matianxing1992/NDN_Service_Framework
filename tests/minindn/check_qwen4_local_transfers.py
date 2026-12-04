#!/usr/bin/env python3
"""Reconcile native Qwen4 peer transfer receipts for a completed MiniNDN run."""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path


ROLES = {
    "full": ("/Layer/Stage/0",),
    "pp2": ("/Layer/Stage/0", "/Layer/Stage/1"),
    "ep2": ("/Layer/Tensor/Rank/0", "/Layer/Tensor/Rank/1"),
}
TIMING_PHASES = {
    "fixed-source-decode", "fixed-source-fetch", "fixed-source-reference",
    "role-step-template-prepare", "role-step-dependency-wait", "epoch-input-wait",
    "onnx-session-lock", "onnx-adapter", "tensor-bundle-sum",
    "core-tensor-data-sign", "core-tensor-data-wire-encode", "core-exact-data-admission",
}


def requests(path):
    with path.open(encoding="utf-8") as stream:
        return [row for line in stream if (row := json.loads(line))["type"] == "request"]


def duration(start, finish):
    if type(start) is not int or type(finish) is not int or not 0 <= start <= finish:
        raise ValueError("invalid native timing interval")
    return finish - start


def event_key(event):
    return event["inferenceEpoch"], event["plannedDataName"]


def index_event(events, event, role):
    key = event_key(event)
    if not key[1] or key in events:
        raise ValueError(f"missing or duplicate transfer receipt for {role}")
    events[key] = role, event


def expected_transfers(layout, roles, epochs):
    result = Counter()
    for epoch in range(epochs):
        if layout == "pp2":
            result[(epoch, "PIPELINE", roles[0], roles[1])] = 3
            if epoch:
                result[(epoch, "decode", roles[1], roles[0])] = 1
        elif layout == "ep2":
            result[(epoch, "PIPELINE", roles[0], roles[1])] = 2
            result[(epoch, "TENSOR_PARTIAL", roles[0], roles[1])] = 40
            result[(epoch, "TENSOR_PARTIAL", roles[1], roles[0])] = 40
    return result


def transfers(layout, rows, epochs):
    sends, receives, fetches = {}, {}, {}
    role_times = {}
    for role, row in rows.items():
        work = row["workStatistics"]
        if (work["droppedTransfers"] or work["invalidTransfers"] or
                row["epochsExecuted"] != epochs or row["prefixTokensRecomputed"] != 0):
            raise ValueError(f"incomplete transfer, epoch, or continuation evidence for {role}")
        timings = {name: value for name, value in work["phases"].items() if name in TIMING_PHASES}
        role_times[role] = dict(processCpuNs=duration(row["startedProcessCpuNs"],
                                                    row["finishedProcessCpuNs"]), phases=timings)
        for event in work["transfers"]:
            if event["localDependency"] or event["phase"] not in ("PIPELINE", "TENSOR_PARTIAL", "decode"):
                continue
            if event["point"] == "output-publication" and event["direction"] == "send":
                index_event(sends, event, role)
            elif event["point"] == "worker-input" and event["direction"] == "receive" and (
                    event["phase"] != "decode" or event["wireBytes"] is not None):
                index_event(receives, event, role)
            elif event["point"] == "coordinator-fetch" and event["direction"] == "receive":
                index_event(fetches, event, role)
    if sends.keys() != receives.keys() or not fetches.keys() <= receives.keys():
        raise ValueError("published peer Data do not match admitted peer Data")
    counts = Counter()
    totals = defaultdict(Counter)
    for key, (producer, sent) in sends.items():
        consumer, received = receives[key]
        phase = sent["phase"]
        if producer == consumer or received["phase"] != phase:
            raise ValueError("peer Data receipt has inconsistent endpoints or phase")
        measures = ("tensorBytes", "wireBytes")
        if any(type(sent[name]) is not int or sent[name] <= 0 or
               sent[name] != received[name] for name in measures):
            raise ValueError("peer Data byte counts differ between publication and admission")
        counts[(key[0], phase, producer, consumer)] += 1
        pair = totals[(phase, producer, consumer)]
        pair.update(objects=1, **{name: sent[name] for name in measures})
        if key in fetches:
            owner, fetch = fetches[key]
            if owner != consumer or fetch["wireBytes"] != sent["wireBytes"]:
                raise ValueError("coordinator fetch does not match peer admission")
            pair.update(coordinatorFetches=1, coordinatorFetchNs=duration(
                fetch["startedSteadyNs"], fetch["finishedSteadyNs"]))
    if counts != expected_transfers(layout, ROLES[layout], epochs):
        raise ValueError(f"unexpected peer Data coverage: {dict(counts)}")
    return dict(roles=role_times, peerData=[dict(phase=phase, producer=producer,
                                               consumer=consumer, **total)
                for (phase, producer, consumer), total in sorted(totals.items())])


def summarize(layout, directory, epochs):
    expected_roles = ROLES[layout]
    requester_rows = requests(directory / "requester-statistics.jsonl")
    if len(requester_rows) != 2:
        raise ValueError("expected two requester turns")
    per_role = defaultdict(dict)
    for path in sorted(directory.glob("provider-*-statistics.jsonl")):
        for row in requests(path):
            by_role = per_role[row["requestId"]]
            if row["role"] in by_role or not row["completionAdmitted"]:
                raise ValueError("duplicate or incomplete provider request")
            by_role[row["role"]] = row
    if set(per_role) != {row["requestId"] for row in requester_rows}:
        raise ValueError("requester and provider request identities differ")
    turns = []
    for index, row in enumerate(requester_rows):
        if row["turn"] != index or not row["completed"]:
            raise ValueError("requester turn did not complete")
        peers = per_role[row["requestId"]]
        if (set(peers) != set(expected_roles) or
                any(peer["planDigest"] != row["planDigest"] for peer in peers.values())):
            raise ValueError("provider roles or plans differ from requester")
        turns.append(dict(turn=index, **transfers(layout, peers, epochs)))
    return dict(layout=layout, epochsPerTurn=epochs,
                boundary="named-data-wire-bytes-counted-once-at-peer-admission",
                timing="native-phase-spans-and-summed-fetch-durations-may-overlap", turns=turns)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("layout", choices=ROLES)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--epochs", type=int, default=4)
    args = parser.parse_args()
    if args.epochs <= 0:
        parser.error("--epochs must be positive")
    try:
        print(json.dumps(summarize(args.layout, args.directory, args.epochs), indent=2))
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
