#!/usr/bin/env python3
"""Compare two Wan RGB24 frame files and print the pixel-difference summary.

Usage: compare-wan-frames.py NEW_DIR_OR_FILE OLD_DIR_OR_FILE [--frames N --width W --height H]

Each argument may be a frames.rgb24 file or a clip directory containing it. The
summary is the JSON evidence used by the 320p cross-layout comparisons: sample
count, max/mean absolute difference and counts above 1/2/4 LSB.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path

import numpy as np


def resolve(argument: str) -> Path:
    path = Path(argument)
    if path.is_dir():
        candidate = path / 'frames.rgb24'
        if not candidate.is_file():
            raise SystemExit(f'missing frames.rgb24 under {path}')
        return candidate
    return path


def main(argv: list[str]) -> int:
    if len(argv) < 3:
        raise SystemExit(__doc__)
    new = np.frombuffer(resolve(argv[1]).read_bytes(), dtype=np.uint8).astype(np.int16)
    old = np.frombuffer(resolve(argv[2]).read_bytes(), dtype=np.uint8).astype(np.int16)
    if new.size != old.size or new.size == 0 or new.size % 3:
        raise SystemExit(f'size mismatch: {new.size} vs {old.size}')
    diff = np.abs(new - old)
    print(json.dumps({
        'samples': int(diff.size),
        'max_abs': int(diff.max()),
        'mean_abs': float(diff.mean()),
        'gt1': int((diff > 1).sum()),
        'gt2': int((diff > 2).sum()),
        'gt4': int((diff > 4).sum()),
    }, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main(sys.argv))
