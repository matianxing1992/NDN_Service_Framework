#!/bin/bash
# Sample per-GPU memory/utilization for a running Slurm allocation child.
#
# Usage: sample-gpu-memory.sh --jobid JOB [--nodes N] [--gpus-per-node K]
#                             [--interval SECONDS] [--output FILE] [--drain FILE]
#
# The owner process launches this after the child allocation reports RUNNING and
# stops it by creating the drain file (or by killing the sampler). The helper
# runs one tiny srun step per sample inside the child allocation, so it shares
# the job's GRES instead of requesting a second allocation.
set -euo pipefail
jobid=''
nodes=1
gpus=1
interval=10
output=/tmp/ndnsf-gpu-samples-$$.log
drain=''
while (( $# )); do
    case "$1" in
        --jobid) jobid=${2:?}; shift 2 ;;
        --nodes) nodes=${2:?}; shift 2 ;;
        --gpus-per-node) gpus=${2:?}; shift 2 ;;
        --interval) interval=${2:?}; shift 2 ;;
        --output) output=${2:?}; shift 2 ;;
        --drain) drain=${2:?}; shift 2 ;;
        *) echo "usage: $0 --jobid JOB [--nodes N] [--gpus-per-node K]" >&2; exit 2 ;;
    esac
done
test -n "$jobid" || { echo "--jobid is required" >&2; exit 2; }
mkdir -p "$(dirname -- "$output")"
while :; do
    if test -n "$drain" && test -f "$drain"; then break; fi
    state=$(squeue -h -j "$jobid" -o %T 2>/dev/null || true)
    case "$state" in RUNNING|COMPLETING) ;; *) break ;; esac
    if ! srun --jobid="$jobid" --overlap -n1 -N"$nodes" -c1 \
            --gpus-per-node="$gpus" \
            nvidia-smi --query-gpu=index,memory.used,utilization.gpu \
            --format=csv,noheader >>"$output" 2>&1; then
        :
    fi
    sleep "$interval"
done
printf 'gpu-sampler finished job=%s samples=%s output=%s\n' \
    "$jobid" "$(wc -l <"$output" 2>/dev/null || echo 0)" "$output"
