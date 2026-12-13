#!/usr/bin/env bash
# Build the isolated Strata expert-parallel candidate from a pinned checkout.
#
# The source tree must be Strata at 3f72fa282604d2405e00a73c928c5076bc0c0df0 with
# Experiments/qwen4-ep/strata-ep-fast-overlap.patch applied and
# Experiments/qwen4-ep/ndnsf-ep-relay.hpp copied to
# engine/include/strata/core/ndnsf-ep-relay.hpp.  The CUDA prefix must provide
# nvcc 12.8 with a `lib64` entry, and CMake must be 3.24 or newer.
set -euo pipefail

source_dir=""
build_dir=""
cuda_prefix=""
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
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$source_dir" || -z "$build_dir" || -z "$cuda_prefix" ]]; then
  echo "usage: build-strata-ep.sh --source DIR --build DIR --cuda PREFIX [--cmake BIN] [--cxx BIN] [--cc BIN]" >&2
  exit 2
fi

test -f "$source_dir/engine/CMakeLists.txt"
test -f "$source_dir/engine/include/strata/core/ndnsf-ep-relay.hpp"
test -x "$cuda_prefix/bin/nvcc"

"$cmake_bin" -G Ninja -S "$source_dir/engine" -B "$build_dir" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$c_compiler" \
  -DCMAKE_CXX_COMPILER="$cxx_compiler" \
  -DCMAKE_CUDA_COMPILER="$cuda_prefix/bin/nvcc" \
  -DCMAKE_CUDA_HOST_COMPILER="$cxx_compiler" \
  -DCMAKE_CUDA_ARCHITECTURES=75-real \
  -DSTRATA_ENABLE_CUDA=ON \
  -DSTRATA_BUILD_TESTS=OFF \
  -DSTRATA_NATIVE_EXPERTS=ON \
  -DSTRATA_GEOMETRY=q4_lite

"$cmake_bin" --build "$build_dir" --target strata -j "$(nproc)"

test -x "$build_dir/strata"
sha256sum "$build_dir/strata"
