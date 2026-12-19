#!/usr/bin/env bash
# Pin the all-layer expert partition implementation on Strata main.
# Until the pin is published, use --url /path/to/the/local/Strata/fork.
set -euo pipefail

url="https://github.com/matianxing1992/Strata.git"
commit="583688251624d59c46d66d710c4c136334bb36af"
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
  echo "usage: prepare-strata-source.sh --destination DIR [--url URL] [--commit SHA1]" >&2
  exit 2
fi

if [[ ! "$commit" =~ ^[a-f0-9]{40}$ ]]; then
  echo "--commit requires a full main commit ID" >&2
  exit 2
fi
if [[ -d "$destination/.git" ]]; then
  if [[ $(git -C "$destination" remote get-url origin) != "$url" ||
        -n $(git -C "$destination" status --porcelain) ]]; then
    echo "use a clean checkout with the requested origin or a new destination" >&2
    exit 2
  fi
  git -C "$destination" fetch --no-tags origin refs/heads/main:refs/remotes/origin/main
else
  git clone --branch main --single-branch --no-tags -- "$url" "$destination"
fi

if ! git -C "$destination" merge-base --is-ancestor "$commit" refs/remotes/origin/main; then
  echo "pin unavailable on origin/main; use --url with a fork containing $commit" >&2
  exit 1
fi
git -C "$destination" checkout --detach --no-overwrite-ignore "$commit"
resolved=$(git -C "$destination" rev-parse HEAD)
test -f "$destination/engine/include/strata/core/ndnsf-ep-relay.hpp"
echo "strata source: $destination"
echo "commit: $resolved"
sha256sum "$destination/engine/include/strata/core/ndnsf-ep-relay.hpp"
