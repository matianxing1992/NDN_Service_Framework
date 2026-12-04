#!/usr/bin/env python3
"""Compare a local Requester's two outputs with the native FULL replay."""

import argparse
import hashlib
import json
from pathlib import Path
import re

from ndnsf_distributed_inference.ops.deployment_config import load_deployment


def compare(config_path, reference_path):
    deployment = load_deployment(config_path)
    turns = deployment["requester"]["turns"]
    replay = reference_path.read_bytes()
    expected = []
    for line in replay.decode("utf-8").splitlines():
        if line.startswith("greedy tokens:"):
            if not re.fullmatch(r"greedy tokens:(?: [0-9]+)+", line):
                raise ValueError("invalid token row in native FULL replay")
            expected.append([int(token) for token in line.split()[2:]])
    if len(turns) != 2 or len(expected) != len(turns):
        raise ValueError("Requester and native FULL replay must each contain two turns")
    results = []
    for index, (turn, reference) in enumerate(zip(turns, expected)):
        output = json.loads(Path(turn["output_file"]).read_text(encoding="utf-8"))
        observed = output["tokenIds"]
        if (not isinstance(observed, list) or
                any(type(token) is not int or token < 0 for token in observed)):
            raise ValueError(f"invalid Requester token sequence at turn {index}")
        if observed != reference:
            raise ValueError(f"Requester token sequence differs from native FULL replay at turn {index}")
        results.append(dict(turn=index, tokenIds=observed))
    return dict(referenceSha256=hashlib.sha256(replay).hexdigest(), turns=results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("deployment", type=Path)
    parser.add_argument("reference", type=Path)
    args = parser.parse_args()
    try:
        evidence = compare(args.deployment, args.reference)
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(evidence, indent=2))


if __name__ == "__main__":
    main()
