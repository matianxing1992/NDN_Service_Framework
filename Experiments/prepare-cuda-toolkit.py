#!/usr/bin/env python3
"""Assemble a CUDA toolkit prefix from the pinned NVIDIA redistributable archives.

The isolated Strata expert-parallel candidate needs a CUDA 12.8 toolchain to
build. This fetches the required redistributable components for a pinned
release, verifies every archive against the digest published in the same
release manifest, and merges them into one prefix with a ready marker.

Usage:
  prepare-cuda-toolkit.py --prefix $HOME/cuda-12.8
"""

import argparse
import json
import shutil
import tarfile
import urllib.request
from hashlib import sha256
from tempfile import TemporaryDirectory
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
        with TemporaryDirectory(dir=destination.parent) as temp:
            staged = Path(temp) / destination.name
            with staged.open("wb") as output:
                shutil.copyfileobj(response, output)
            staged.replace(destination)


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
        if item.is_dir() and not item.is_symlink():
            merge_tree(item, destination)
            item.rmdir()
        else:
            item.replace(destination)


def merge(archive, prefix):
    with TemporaryDirectory(dir=prefix.parent) as temp:
        staging = Path(temp)
        with tarfile.open(archive) as handle:
            handle.extractall(staging, filter="data")
        roots = list(staging.iterdir())
        if len(roots) != 1 or not roots[0].is_dir() or roots[0].is_symlink():
            raise SystemExit(f"unexpected archive layout in {archive.name}")
        merge_tree(roots[0], prefix)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, type=Path)
    arguments = parser.parse_args()

    prefix = arguments.prefix
    prefix.mkdir(parents=True, exist_ok=True)
    marker = prefix / READY_MARKER
    marker.unlink(missing_ok=True)
    # For offline preparation, pre-place the release manifest alongside the archives.
    workdir = prefix.parent / (prefix.name + "-archives")
    workdir.mkdir(parents=True, exist_ok=True)

    metadata = workdir / Path(REDIST).name
    if not metadata.exists():
        download(REDIST, metadata)
    manifest = json.loads(metadata.read_bytes())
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
    if not lib64.is_dir():
        raise SystemExit("CUDA library directory missing after merge")
    receipt = {
        "release": manifest.get("release_label"),
        "components": installed,
    }
    with TemporaryDirectory(dir=marker.parent) as temp:
        staged = Path(temp) / READY_MARKER
        staged.write_text(json.dumps(receipt, indent=1, sort_keys=True) + "\n")
        staged.replace(marker)
    print(f"ready marker: {marker}")


if __name__ == "__main__":
    main()
