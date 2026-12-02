#!/usr/bin/env bash
# Read-only Spec 273 Tiger resource snapshot. Never submits or cancels jobs.
set -euo pipefail
REMOTE=${1:-itiger}
ssh -o BatchMode=yes "$REMOTE" '
set -e
date -Iseconds
echo "== sinfo =="
sinfo -N -h -o "%N|%P|%t|%G|%m|%E" | sort
echo "== alloc/cfg =="
for node in $(sinfo -N -h -o "%N" | sort -u); do
  printf "%s " "$node"
  scontrol show node "$node" -o | tr " " "\n" |
    grep -E "State=|AllocTRES=|CfgTRES=|RealMemory=|AllocMem=" | tr "\n" " "
  echo
done
echo "== own jobs =="
squeue -h -u "$USER" -o "%i|%P|%T|%D|%R|%C|%m"
echo "== project =="
df -h "/project/$USER" | tail -1
'
