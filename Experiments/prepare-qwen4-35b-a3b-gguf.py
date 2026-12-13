#!/usr/bin/env python3
"""Fetch the sealed Qwen4-35B-A3B UD-IQ4_XS GGUF shards declared by a tracked recipe.

The recipe is the input authority: file names, byte counts and SHA-256 digests
come from it, and the pinned upstream revision is recorded here so a later run
reproduces the same bytes.  Nothing is accepted without a digest match, and a
missing or corrupt shard leaves no ready marker.

Usage:
  prepare-qwen4-35b-a3b-gguf.py --recipe Experiments/recipes/qwen4-35b-a3b-ud-iq4-xs.json \\
      --destination /home/ndn/models/qwen4-35b-a3b/UD-IQ4_XS
"""

import argparse
import json
import os
import sys
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from pathlib import Path
from urllib.request import Request, urlopen

REPOSITORY = "unsloth/Qwen4-35B-A3B-GGUF"
REVISION = "252c8a4e6592fd0e6e9a603f0230eb55eddcbe5c"
SEGMENT_BYTES = 64 * 1024 * 1024
READY_MARKER = "READY.json"


def shard_url(filename):
    return (f"https://huggingface.co/{REPOSITORY}/resolve/"
            f"{REVISION}/UD-IQ4_XS/{filename}?download=true")


def digest_of(path):
    value = sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 22), b""):
            value.update(block)
    return value.hexdigest()


def fetch_range(task):
    fd, url, first, stop, size = task
    headers = {"Range": f"bytes={first}-{stop - 1}"}
    last = None
    for _ in range(5):
        position = first
        try:
            with urlopen(Request(url, headers=headers), timeout=60) as response:
                if response.status != 206 or response.headers.get("Content-Range") != (
                        f"bytes {first}-{stop - 1}/{size}"):
                    raise ValueError("unexpected Content-Range")
                while position < stop:
                    block = response.read(min(1 << 20, stop - position))
                    if not block:
                        raise OSError("early end of range")
                    position += os.pwrite(fd, block, position)
            return
        except Exception as error:  # noqa: BLE001 - retried, then reported
            last = error
    raise RuntimeError(f"range {first}-{stop} failed: {last}")


def prepare_shard(destination, shard):
    name = shard["file"]
    size = int(shard["bytes"])
    expected = shard["digest"].split(":", 1)[-1]
    final = destination / name
    if final.exists():
        if final.stat().st_size == size and digest_of(final) == expected:
            return True
        print(f"{name}: existing file does not match the recipe", file=sys.stderr)
        return False
    partial = final.with_suffix(".gguf.part")
    fd = os.open(partial, os.O_WRONLY | os.O_CREAT, 0o644)
    try:
        url = shard_url(name)
        tasks = [(fd, url, first, min(first + SEGMENT_BYTES, size), size)
                 for first in range(0, size, SEGMENT_BYTES)]
        with ThreadPoolExecutor(max_workers=8) as pool:
            list(pool.map(fetch_range, tasks))
    finally:
        os.close(fd)
    if partial.stat().st_size != size or digest_of(partial) != expected:
        print(f"{name}: downloaded bytes do not match the recipe", file=sys.stderr)
        return False
    partial.replace(final)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--recipe", required=True, type=Path)
    parser.add_argument("--destination", required=True, type=Path)
    arguments = parser.parse_args()

    recipe = json.loads(arguments.recipe.read_text())
    if recipe.get("schema") != "ndnsf-di-gguf-folder-v1":
        raise SystemExit("unexpected recipe schema")
    arguments.destination.mkdir(parents=True, exist_ok=True)

    ready = []
    for shard in recipe["shards"]:
        if not prepare_shard(arguments.destination, shard):
            raise SystemExit(f"preparation failed for {shard['file']}")
        ready.append({"file": shard["file"], "bytes": int(shard["bytes"]),
                      "sha256": shard["digest"].split(":", 1)[-1]})
        print(f"{shard['file']}: verified")

    marker = arguments.destination / READY_MARKER
    marker.write_text(json.dumps({
        "repository": REPOSITORY,
        "revision": REVISION,
        "architecture": recipe.get("architecture"),
        "tokenizerDigest": recipe.get("tokenizerDigest"),
        "shards": ready,
    }, indent=1, sort_keys=True) + "\n")
    print(f"ready marker: {marker}")


if __name__ == "__main__":
    main()
