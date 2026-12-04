#!/usr/bin/env python3
"""Check rank-local expert diagnostics from an actual Qwen4 MiniNDN run."""

import argparse
from itertools import accumulate
import json
from pathlib import Path
import re


LAYERS = 40
EXPERTS_PER_RANK = 128
TOP_K = 8
ROUTE = re.compile(
    r"QWEN4_EXPERT_ROUTE output=layer(\d+)\.partial([01]) tokens=(\d+) top_k=(\d+) "
    r"begin=(\d+) end=(\d+) global=([\d,]+) executed=([\d,-]+)\s*$")


def read_rank(path, rank, epochs, *, combined=False):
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
            if combined and owner != rank:
                continue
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


def compare_full_reference(actual, path, fixture_path, epochs):
    fixture = json.loads(fixture_path.read_text(encoding="utf-8"))
    turns = fixture["turns"]
    generated = fixture["maxNewTokens"]
    if len(turns) != 2 or not all(isinstance(turn, list) and turn for turn in turns) or (
            type(generated) is not int or generated < 1 or epochs != 2 * (1 + generated)):
        raise ValueError("expert route epochs do not match the frozen two-turn workload")
    suffixes = [width for turn in turns for width in (len(turn), *([1] * generated))]
    prefixes = list(accumulate(suffixes))
    reference0, _ = read_rank(path, 0, epochs, combined=True)
    reference1, _ = read_rank(path, 1, epochs, combined=True)
    if reference0 != reference1:
        raise ValueError("FULL top-k differs between its two local expert branches")
    for layer, (observed, replayed) in enumerate(zip(actual, reference0)):
        for epoch, (selected, full) in enumerate(zip(observed, replayed)):
            suffix, prefix = suffixes[epoch] * TOP_K, prefixes[epoch] * TOP_K
            if len(selected) != suffix or len(full) != prefix:
                raise ValueError(f"wrong expert route token extent at layer {layer}, epoch {epoch}")
            if selected != full[-suffix:]:
                raise ValueError(f"expert routes differ from FULL at layer {layer}, epoch {epoch}")
    return sum(suffixes) * LAYERS * TOP_K


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rank0", type=Path)
    parser.add_argument("rank1", type=Path)
    parser.add_argument("--epochs", type=int, required=True)
    parser.add_argument("--reference", type=Path, help="combined FULL replay trace")
    parser.add_argument("--fixture", type=Path, help="frozen two-turn token fixture")
    args = parser.parse_args()
    if args.epochs <= 0 or bool(args.reference) != bool(args.fixture):
        parser.error("provide a positive epoch count and pair --reference with --fixture")
    try:
        rank0, first_hits = read_rank(args.rank0, 0, args.epochs)
        rank1, second_hits = read_rank(args.rank1, 1, args.epochs)
        if rank0 != rank1:
            raise ValueError("global top-k expert selections differ between ranks")
        result = dict(layers=LAYERS, epochs=args.epochs, localHits=[first_hits, second_hits])
        if args.reference:
            result["fullReferenceChoices"] = compare_full_reference(
                rank0, args.reference, args.fixture, args.epochs)
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(result))


if __name__ == "__main__":
    main()
