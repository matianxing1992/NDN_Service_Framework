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

# ---------------------------------------------------------------------------
# Prerequisites this script does NOT provide. Provision them before running it.
#
#   * Network access to the upstream host named below (or a pre-populated
#     offline copy in the directory this script documents).
#   * Disk space for everything it writes (see the sizes in the docstring).
#   * The host toolchain listed in Experiments/qwen4-ep/build-strata-ep.sh
#     (g++-12, CMake >= 3.24, CUDA 12.8 with a `lib64` entry).
#   * Root privileges for the EP runs (netns + two NFDs); see
#     Experiments/qwen4-ep/run-real-ep.py.
# ---------------------------------------------------------------------------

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
    # The two shards are 20.5 GB + 11.5 GB; refuse early when the destination
    # filesystem cannot hold them plus the derived profile.
    try:
        free = os.statvfs(arguments.destination if arguments.destination.exists()
                          else arguments.destination.parent).f_bavail * os.statvfs(
                              arguments.destination if arguments.destination.exists()
                              else arguments.destination.parent).f_frsize
    except OSError:
        free = 0
    if free and free < 40 * 1024 ** 3:
        raise SystemExit(f"destination has {free / 1024 ** 3:.1f} GiB free; "
                         "the shards need about 32 GiB plus the derived profile")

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
