#!/usr/bin/env python3
"""Check rank-local expert diagnostics from an actual Qwen4 MiniNDN run."""

import argparse
import json
from pathlib import Path
import re


LAYERS = 40
EXPERTS_PER_RANK = 128
TOP_K = 8
ROUTE = re.compile(
    r"QWEN4_EXPERT_ROUTE output=layer(\d+)\.partial([01]) tokens=(\d+) top_k=(\d+) "
    r"begin=(\d+) end=(\d+) global=([\d,]+) executed=([\d,-]+)\s*$")


def read_rank(path, rank, epochs):
    begin, end = rank * EXPERTS_PER_RANK, (rank + 1) * EXPERTS_PER_RANK
    layers = [[] for _ in range(LAYERS)]
    local_hits = 0
    with path.open(encoding="utf-8") as log:
        for line in log:
            if "QWEN4_EXPERT_ROUTE" not in line:
                continue
            match = ROUTE.search(line)
            if match is None:
                raise ValueError(f"invalid route line in {path}")
            layer, owner, tokens, top_k, lo, hi = map(int, match.groups()[:6])
            selected, executed = [tuple(map(int, value.split(","))) for value in match.groups()[6:]]
            if (layer >= LAYERS or owner != rank or not 0 < tokens <= 256 or top_k != TOP_K or
                    (lo, hi) != (begin, end) or len(selected) != tokens * TOP_K or
                    any(not 0 <= expert < 2 * EXPERTS_PER_RANK for expert in selected) or
                    any(len(set(selected[i:i + TOP_K])) != TOP_K for i in range(0, len(selected), TOP_K)) or
                    executed != tuple(expert if begin <= expert < end else -1 for expert in selected)):
                raise ValueError(f"invalid expert selection at rank {rank}, layer {layer}")
            layers[layer].append(selected)
            local_hits += sum(expert >= 0 for expert in executed)
    if not all(len(observations) == epochs for observations in layers) or local_hits == 0:
        raise ValueError(f"incomplete expert routing at rank {rank}")
    return layers, local_hits


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rank0", type=Path)
    parser.add_argument("rank1", type=Path)
    parser.add_argument("--epochs", type=int, required=True)
    args = parser.parse_args()
    try:
        rank0, first_hits = read_rank(args.rank0, 0, args.epochs)
        rank1, second_hits = read_rank(args.rank1, 1, args.epochs)
        if rank0 != rank1:
            raise ValueError("global top-k expert selections differ between ranks")
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(dict(layers=LAYERS, epochs=args.epochs, localHits=[first_hits, second_hits])))


if __name__ == "__main__":
    main()
