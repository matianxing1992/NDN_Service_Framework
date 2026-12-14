#!/usr/bin/env bash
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
# Fetch the Strata source for the Spec 285 expert-parallel candidate.
#
# The candidate is an external dependency, so its exact bytes must come from a pinned
# remote commit rather than from a developer directory. The fork maintains main only, so
# the pin is a main commit; never a branch name. The default remote is the fork
# that carries the NDNSF relay hook and the prefill batching change; pass --url to use a
# different remote (for example the upstream repository) and --commit to pin another
# revision.
set -euo pipefail

url="https://github.com/matianxing1992/Strata.git"
commit="e21146d3431e86411c2f1c4d2bd25eeb1c4a32d3"  # fork main: spec285-ep merged, branch deleted
destination=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --url) url="$2"; shift 2 ;;
    --commit) commit="$2"; shift 2 ;;
    --destination) destination="$2"; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$destination" ]]; then
  echo "usage: prepare-strata-source.sh --destination DIR [--url URL] [--commit REF]" >&2
  exit 2
fi

if [[ -d "$destination/.git" ]]; then
  git -C "$destination" fetch --tags --force origin
else
  git clone "$url" "$destination"
fi

git -C "$destination" checkout --force "$commit"
resolved=$(git -C "$destination" rev-parse HEAD)
test -f "$destination/engine/include/strata/core/ndnsf-ep-relay.hpp"
echo "strata source: $destination"
echo "commit: $resolved"
sha256sum "$destination/engine/include/strata/core/ndnsf-ep-relay.hpp"
