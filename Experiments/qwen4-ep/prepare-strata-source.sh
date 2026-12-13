#!/usr/bin/env bash
# Fetch the Strata source for the Spec 285 expert-parallel candidate.
#
# The candidate is an external dependency, so its exact bytes must come from a pinned
# remote commit rather than from a developer directory. The default remote is the fork
# that carries the NDNSF relay hook and the prefill batching change; pass --url to use a
# different remote (for example the upstream repository) and --commit to pin another
# revision.
set -euo pipefail

url="https://github.com/matianxing1992/Strata.git"
commit="spec285-ep"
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
