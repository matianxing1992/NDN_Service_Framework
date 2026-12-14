#!/usr/bin/env bash
# ---------------------------------------------------------------------------
# Prerequisites this script does NOT provide. Provision them before running it.
#
#   * CUDA 12.8 toolkit with a `lib64` entry (Experiments/prepare-cuda-toolkit.py
#     assembles one; nvcc 12.8 with g++-10 silently ignores -std=c++20).
#   * Host compiler g++-12 (or newer); the script refuses older ones below.
#   * CMake >= 3.24 (the system 3.16 cannot configure Strata).
#   * The Strata source already carrying the relay header; use
#     Experiments/qwen4-ep/prepare-strata-source.sh to fetch it from the fork.
#   * Python >= 3.10 and the `regex` module for the profile tools
#     (terminal/tools/iq_pack.py and strata_tokenizer.py).
# ---------------------------------------------------------------------------
# Build the isolated Strata expert-parallel candidate from a pinned checkout.
#
# The source tree must be the fork's main commit that already carries the relay
# work (engine/include/strata/core/ndnsf-ep-relay.hpp, the block framing and the
# block job); Experiments/qwen4-ep/strata-ep-fast-overlap.patch is the historical
# patch for that work and must NOT be applied again on top of main.  The CUDA
# prefix must provide nvcc 12.8 with a `lib64` entry, and CMake must be 3.24 or
# newer.  --arch selects the CUDA architecture (default 75-real; an RTX 3060 host
# needs 86-real).
set -euo pipefail

source_dir=""
build_dir=""
cuda_prefix=""
cuda_arch="75-real"
cmake_bin="${CMAKE:-cmake}"
cxx_compiler="${CXX_COMPILER:-/usr/bin/g++-12}"
c_compiler="${C_COMPILER:-/usr/bin/gcc-12}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --source) source_dir="$2"; shift 2 ;;
    --build) build_dir="$2"; shift 2 ;;
    --cuda) cuda_prefix="$2"; shift 2 ;;
    --cmake) cmake_bin="$2"; shift 2 ;;
    --cxx) cxx_compiler="$2"; shift 2 ;;
    --cc) c_compiler="$2"; shift 2 ;;
    --arch) cuda_arch="$2"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$source_dir" || -z "$build_dir" || -z "$cuda_prefix" ]]; then
  echo "usage: build-strata-ep.sh --source DIR --build DIR --cuda PREFIX [--cmake BIN] [--cxx BIN] [--cc BIN] [--arch ARCH]" >&2
  exit 2
fi

test -f "$source_dir/engine/CMakeLists.txt"
test -f "$source_dir/engine/include/strata/core/ndnsf-ep-relay.hpp"
test -x "$cuda_prefix/bin/nvcc"

nvcc_version=$("$cuda_prefix/bin/nvcc" --version | sed -n 's/.*release \([0-9]*\)\.\([0-9]*\).*/\1.\2/p' | head -1)
case "$nvcc_version" in
  12.*) ;;
  *) echo "build-strata-ep.sh: nvcc $nvcc_version is not CUDA 12.x ($cuda_prefix)" >&2; exit 2 ;;
esac
test -e "$cuda_prefix/lib64" || {
  echo "build-strata-ep.sh: $cuda_prefix/lib64 is missing; nvcc links against lib64" >&2; exit 2; }

compiler_major=$("$cxx_compiler" -dumpversion | cut -d. -f1)
if [ "$compiler_major" -lt 11 ]; then
  echo "build-strata-ep.sh: $cxx_compiler is GCC $compiler_major; nvcc 12.8 needs GCC 11 or newer for -std=c++20" >&2
  exit 2
fi

cmake_version=$("$cmake_bin" --version | head -1 | sed 's/.*version \([0-9]*\)\.\([0-9]*\).*/\1 \2/')
cmake_major=${cmake_version% *}; cmake_minor=${cmake_version#* }
if [ "$cmake_major" -lt 3 ] || { [ "$cmake_major" -eq 3 ] && [ "$cmake_minor" -lt 24 ]; }; then
  echo "build-strata-ep.sh: $cmake_bin is $cmake_major.$cmake_minor; Strata needs CMake 3.24 or newer" >&2
  exit 2
fi

"$cmake_bin" -G Ninja -S "$source_dir/engine" -B "$build_dir" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$c_compiler" \
  -DCMAKE_CXX_COMPILER="$cxx_compiler" \
  -DCMAKE_CUDA_COMPILER="$cuda_prefix/bin/nvcc" \
  -DCMAKE_CUDA_HOST_COMPILER="$cxx_compiler" \
  -DCMAKE_CUDA_ARCHITECTURES="$cuda_arch" \
  -DSTRATA_ENABLE_CUDA=ON \
  -DSTRATA_BUILD_TESTS=OFF \
  -DSTRATA_NATIVE_EXPERTS=ON \
  -DSTRATA_GEOMETRY=q4_lite

"$cmake_bin" --build "$build_dir" --target strata -j "$(nproc)"

test -x "$build_dir/strata"
sha256sum "$build_dir/strata"
