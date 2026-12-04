#!/bin/bash
# Retire reviewed Wan scratch paths after their retained evidence was verified.
#
# Usage: cleanup-run-tmp.sh [--root DIR] [--dry-run] [--min-age-minutes N]
#                           [--path ABSOLUTE_PATH]...
# A dry run without --path lists candidates. Deletion needs the exact paths.
set -euo pipefail
umask 077

root=/tmp
dry_run=0
min_age_minutes=60
paths=()
while (( $# )); do
    case "$1" in
        --root) root=${2:?--root needs a directory}; shift 2 ;;
        --dry-run) dry_run=1; shift ;;
        --min-age-minutes) min_age_minutes=${2:?--min-age-minutes needs a number}; shift 2 ;;
        --path) paths+=("${2:?--path needs an absolute path}"); shift 2 ;;
        *) echo "usage: $0 [--root DIR] [--dry-run] [--min-age-minutes N] [--path PATH]..." >&2; exit 2 ;;
    esac
done
[[ "$min_age_minutes" =~ ^[1-9][0-9]{0,8}$ ]] || { echo CLEANUP_AGE_INVALID >&2; exit 2; }
now=$(date +%s)
uid=$(id -u)
account=$(id -un)

[[ -d "$root" && "$root" == "$(realpath -- "$root")" && "$root" != / ]] || exit 2
case "$root" in
    /tmp|/tmp/*) ;;
    /var/tmp|/var/tmp/*) (( dry_run )) || { echo CLEANUP_SYSTEM_TMP_READ_ONLY >&2; exit 2; } ;;
    *) echo CLEANUP_TMP_ROOT_INVALID >&2; exit 2 ;;
esac
if (( ${#paths[@]} == 0 )); then
    (( dry_run )) || { echo 'CLEANUP_EXACT_PATHS_REQUIRED' >&2; exit 2; }
    shopt -s nullglob
    paths=("$root"/wan271-*)
fi
for path in "${paths[@]}"; do
    [[ "${path%/*}" == "$root" && "${path##*/}" =~ ^wan271-[a-zA-Z0-9._-]+$ ]] || exit 2
done

queued=$(squeue -u "$account" -h -o %i)
active=$(printf '%s\n%s\n' "$queued" "${SLURM_JOB_ID:-}" | sed -n 's/^\([0-9]\+\).*$/\1/p' | sort -u)
jobs=
for id in $active; do
    jobs+=$(scontrol show job "$id" -o)$'\n'
done
mounts=$(findmnt -rn -o TARGET)

removed=0
kept=0
for path in "${paths[@]}"; do
    [[ -d "$path" && ! -L "$path" && $(stat -c %u -- "$path") == "$uid" ]] || {
        echo "KEPT unowned-or-missing $path"; kept=$((kept + 1)); continue;
    }
    identity=$(stat -c '%d:%i:%u' -- "$path")
    name=${path##*/}
    skip=0
    for id in $active; do
        case "$name" in *-"$id"|*"$id"-*) skip=1 ;; esac
    done
    [[ "$jobs" != *"$path"* ]] || skip=1
    while IFS= read -r mount; do
        case "$mount" in "$path"|"$path"/*) skip=1 ;; esac
    done <<< "$mounts"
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
            foreign=$(find "$path" -xdev ! -uid "$uid" -print -quit)
            if [[ -n "$foreign" ]]; then
                echo "KEPT foreign-owner $path"
                kept=$((kept + 1))
                continue
            fi
            if (( dry_run )); then
                echo "DRY-RUN $path"
            else
                [[ "$(squeue -u "$account" -h -o %i)" == "$queued" ]] || {
                    echo 'CLEANUP_ACTIVE_JOBS_CHANGED' >&2; exit 4;
                }
                [[ ! -L "$path" && "$(stat -c '%d:%i:%u' -- "$path")" == "$identity" ]] || {
                    echo 'CLEANUP_PATH_IDENTITY_CHANGED' >&2; exit 4;
                }
                rm -rf --one-file-system -- "$path"
                [[ ! -e "$path" && ! -L "$path" ]]
                echo "REMOVED $path"
            fi
            removed=$((removed + 1)) ;;
        *) kept=$((kept + 1)) ;;
    esac
done
printf 'root=%s removed=%d kept=%d active_jobs=%s\n' \
    "$root" "$removed" "$kept" "$(echo $active | tr ' ' ',')"
