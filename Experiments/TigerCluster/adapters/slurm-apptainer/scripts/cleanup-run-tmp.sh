#!/bin/bash
# Remove expired Wan run directories from a node-local tmp root, keeping images,
# payload caches and any directory that belongs to an active Slurm job.
#
# Usage: cleanup-run-tmp.sh [--root DIR] [--dry-run] [--min-age-minutes N]
# The allowlist is intentionally narrow: only names starting with wan271- and
# matching a run output/runtime/scratch/diagnostic pattern are removed.  Anything
# whose name contains an active job id is skipped, because an owner job may still
# be waiting for a child allocation that has not started yet.
set -euo pipefail
umask 077

root=/tmp
dry_run=0
min_age_minutes=60
while (( $# )); do
    case "$1" in
        --root) root=${2:?--root needs a directory}; shift 2 ;;
        --dry-run) dry_run=1; shift ;;
        --min-age-minutes) min_age_minutes=${2:?--min-age-minutes needs a number}; shift 2 ;;
        *) echo "usage: $0 [--root DIR] [--dry-run] [--min-age-minutes N]" >&2; exit 2 ;;
    esac
done
[[ "$min_age_minutes" =~ ^[1-9][0-9]{0,8}$ ]] || { echo CLEANUP_AGE_INVALID >&2; exit 2; }
now=$(date +%s)

test -d "$root" || { echo "tmp root missing: $root" >&2; exit 2; }
root=$(realpath -e -- "$root")
case "$root" in
    /tmp|/tmp/*) ;;
    /var/tmp|/var/tmp/*) (( dry_run )) || { echo CLEANUP_SYSTEM_TMP_READ_ONLY >&2; exit 2; } ;;
    *) echo CLEANUP_TMP_ROOT_INVALID >&2; exit 2 ;;
esac

ids=$(squeue -u "$(id -un)" -h -o %i) || { echo CLEANUP_ACTIVE_JOB_CHECK_FAILED >&2; exit 3; }
active=$(printf '%s\n' "$ids" "${SLURM_JOB_ID:-}" | sed -nE 's/^([0-9]+).*/\1/p' | sort -u)

removed=0
kept=0
for path in "$root"/wan271-*; do
    [[ -d "$path" && ! -L "$path" && -O "$path" ]] || continue
    name=${path##*/}
    skip=0
    for id in $active; do
        case "$name" in *-"$id"|*"$id"-*) skip=1 ;; esac
    done
    age=$(( now - $(stat -c %Y -- "$path") ))
    if (( age < min_age_minutes * 60 )); then
        kept=$((kept + 1))
        continue
    fi
    if (( skip )) || [[ $name == wan271-manifest-image-* || $name == wan271-tp-physical-* ||
                        $name == wan271-edge-ops-* || $name == wan271-retain* ]]; then
        kept=$((kept + 1))
        continue
    fi
    case "$name" in
        *-output-*|wan271-pp-one-*|wan271-tp-diag-*|wan271-pp-budget-*|wan271-dispatch-trace-delivery|wan271-*-runtime-*|wan271-*-scratch-*|wan271-hybrid-*)
            if (( dry_run )); then
                echo "DRY-RUN $path"
            else
                rm -rf -- "$path"
                echo "REMOVED $path"
            fi
            removed=$((removed + 1)) ;;
        *) kept=$((kept + 1)) ;;
    esac
done
printf 'root=%s removed=%d kept=%d active_jobs=%s\n' \
    "$root" "$removed" "$kept" "$(echo $active | tr ' ' ',')"
