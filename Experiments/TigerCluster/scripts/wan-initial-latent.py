#!/usr/bin/env python3
"""Reproduce the native Wan initial latent from its seed.

The native requester derives its initial latent with std::mt19937_64 and the
cos/sin Box-Muller transform in NDNSF-DistributedInference/cpp/adapters/wan/
wan-generation.cpp:initialNoise.  This helper emits the identical float32
little-endian bytes for a given seed and latent shape so an independent
reference run can reuse the exact same model input, and prints the digest the
native run records as initial_latent_digest.

Usage: wan-initial-latent.py --seed 0 --shape 48,7,20,20 --output FILE
"""
from __future__ import annotations

import argparse
import hashlib
import math
import struct

MASK = (1 << 64) - 1
UPPER = 0xFFFFFFFF80000000
LOWER = 0x7FFFFFFF
MATRIX_A = 0xB5026F5AA96619E9
TWO_PI = 6.2831853071795864769


class Mt19937_64:
    def __init__(self, seed: int) -> None:
        self.state = [0] * 312
        self.state[0] = seed & MASK
        for index in range(1, 312):
            previous = self.state[index - 1]
            self.state[index] = (
                6364136223846793005 * (previous ^ (previous >> 62)) + index
            ) & MASK
        self.index = 312

    def _twist(self) -> None:
        for index in range(312):
            value = (self.state[index] & UPPER) | (self.state[(index + 1) % 312] & LOWER)
            value = (value >> 1) ^ (MATRIX_A if value & 1 else 0)
            self.state[index] = self.state[(index + 156) % 312] ^ value
        self.index = 0

    def next(self) -> int:
        if self.index >= 312:
            self._twist()
        value = self.state[self.index]
        self.index += 1
        value ^= (value >> 29) & 0x5555555555555555
        value ^= (value << 17) & 0x71D67FFFEDA60000
        value ^= (value << 37) & 0xFFF7EEE000000000
        value ^= value >> 43
        return value & MASK

    def uniform(self) -> float:
        return float((self.next() >> 11) + 1) * (2.0 ** -53)


def initial_latent(seed: int, cells: int) -> bytes:
    random = Mt19937_64(seed)
    output = bytearray()
    index = 0
    while index < cells:
        radius = math.sqrt(-2.0 * math.log(random.uniform()))
        angle = TWO_PI * random.uniform()
        output += struct.pack('<f', radius * math.cos(angle))
        if index + 1 < cells:
            output += struct.pack('<f', radius * math.sin(angle))
        index += 2
    return bytes(output)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--seed', type=int, required=True)
    parser.add_argument('--shape', required=True, help='comma-separated latent shape without batch')
    parser.add_argument('--output', required=True)
    args = parser.parse_args()
    cells = 1
    for value in args.shape.split(','):
        cells *= int(value)
    data = initial_latent(args.seed, cells)
    with open(args.output, 'wb') as stream:
        stream.write(data)
    print(f'bytes={len(data)} digest=sha256:{hashlib.sha256(data).hexdigest()}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
