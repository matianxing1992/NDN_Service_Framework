#!/usr/bin/env python3
"""Assemble a CUDA toolkit prefix from the pinned NVIDIA redistributable archives.

The isolated Strata expert-parallel candidate needs a CUDA 12.8 toolchain to
build, and this host has no `nvcc` and no distribution package that provides
one.  This fetches the required redistributable components for a pinned
release, verifies every archive against the digest published in the same
release manifest, and merges them into one prefix with a ready marker.

Usage:
  prepare-cuda-toolkit.py --prefix /home/ndn/cuda-12.8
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
import shutil
import tarfile
import urllib.request
from hashlib import sha256
from pathlib import Path

REDIST = "https://developer.download.nvidia.com/compute/cuda/redist/redistrib_12.8.1.json"
COMPONENTS = (
    "cuda_nvcc",
    "cuda_cuobjdump",
    "cuda_cuxxfilt",
    "cuda_cudart",
    "cuda_cccl",
    "cuda_nvrtc",
    "libnvjitlink",
    "libcublas",
    "cuda_nvtx",
    "cuda_profiler_api",
    "cuda_nvml_dev",
    "cuda_cupti",
)
READY_MARKER = "READY.json"


def download(url, destination):
    with urllib.request.urlopen(url, timeout=120) as response:
        destination.write_bytes(response.read())


def digest_of(path):
    value = sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 22), b""):
            value.update(block)
    return value.hexdigest()


def merge_tree(source, target):
    """Move one extracted tree into the prefix, merging shared bin/include/lib dirs."""
    target.mkdir(parents=True, exist_ok=True)
    for item in sorted(source.iterdir()):
        destination = target / item.name
        if item.is_dir():
            merge_tree(item, destination)
            item.rmdir()
        else:
            item.replace(destination)


def merge(archive, prefix):
    staging = prefix.parent / (prefix.name + "-staging")
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)
    with tarfile.open(archive) as handle:
        handle.extractall(staging)
    roots = [path for path in staging.iterdir() if path.is_dir()]
    if len(roots) != 1:
        raise SystemExit(f"unexpected archive layout in {archive.name}")
    merge_tree(roots[0], prefix)
    shutil.rmtree(staging)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path)
    arguments = parser.parse_args()

    manifest = json.loads(urllib.request.urlopen(REDIST, timeout=60).read())
    prefix = arguments.prefix
    prefix.mkdir(parents=True, exist_ok=True)
    # Offline use: pre-place the component archives here and the script will
    # verify their digests and skip the download.
    workdir = prefix.parent / (prefix.name + "-archives")
    workdir.mkdir(parents=True, exist_ok=True)

    installed = []
    for component in COMPONENTS:
        entry = manifest[component]["linux-x86_64"]
        archive = workdir / Path(entry["relative_path"]).name
        if not archive.exists():
            download("https://developer.download.nvidia.com/compute/cuda/redist/"
                     + entry["relative_path"], archive)
        actual = digest_of(archive)
        if actual != entry["sha256"]:
            raise SystemExit(f"{component}: digest mismatch ({actual})")
        merge(archive, prefix)
        installed.append({"component": component, "version": manifest[component]["version"],
                          "sha256": actual})
        print(f"{component}: verified and merged")

    nvcc = prefix / "bin" / "nvcc"
    if not nvcc.exists():
        raise SystemExit("nvcc missing after merge")
    # The redistributable archives ship `lib/`; nvcc links against `lib64/`.
    lib64 = prefix / "lib64"
    if not lib64.exists():
        lib64.symlink_to("lib")
    (prefix / READY_MARKER).write_text(json.dumps({
        "release": manifest.get("release_label"),
        "components": installed,
    }, indent=1, sort_keys=True) + "\n")
    print(f"ready marker: {prefix / READY_MARKER}")


if __name__ == "__main__":
    main()
