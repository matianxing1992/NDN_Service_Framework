#!/bin/bash
# Rebind the hybrid DiT role budgets for a candidate catalog and regenerate the
# mode workloads so the same graph can run on smaller GPUs.
# Usage: sbatch rebind-hybrid-dit.sbatch MODE BATCH_DIR CACHE IMAGE OUT_DIR WEIGHT_GIB
set -euo pipefail
umask 077
mode=${1:?mode (tp-pp or pp-tp)}
batch=${2:?batch/stage dir}
cache=${3:?payload cache under /project or a job-local staged copy}
image=${4:?SIF with di-prepare-wan-checkpoint}
output=${5:?output directory}
weight_gib=${6:-10}
app=${APPTAINER:-/home/tma1/.local/opt/apptainer-1.5.3-spec217/bin/apptainer}

case "$mode" in tp-pp|pp-tp) ;; *) echo "unsupported mode: $mode" >&2; exit 2 ;; esac
test -d "$cache/payloads" && test -f "$image"
case "$weight_gib" in ''|*[!0-9]*) echo "weight_gib must be an integer" >&2; exit 2 ;; esac

mkdir -m 700 "$output"
exec >"$output/prepare.log" 2>&1
stage=$(mktemp -d "/tmp/ndnsf-di-hybrid-rebind-${SLURM_JOB_ID:-manual}.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
mkdir -m 700 "$stage/apptainer-tmp"
export APPTAINER_DISABLE_CACHE=true
export APPTAINER_TMPDIR="$stage/apptainer-tmp"
unset APPTAINER_CACHEDIR
findmnt -T "$stage" -o TARGET,SOURCE,FSTYPE
df -B1 "$stage"

python3 -B - "$batch/$mode-dit.json" "$cache" "$stage" "$weight_gib" <<'PY'
import json
import re
import sys
from pathlib import Path

catalog, cache, stage = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
weight = int(sys.argv[4]) << 30
document = json.loads(catalog.read_bytes())
for budget in document['splitter']['resources_by_role'].values():
    budget['weight_bytes'] = weight
source = document['source']
for field, digest, size in (('file', 'digest', 'bytes'),
                            ('initializer_file', 'initializer_digest', 'initializer_bytes')):
    tagged = source[digest]
    assert re.fullmatch('sha256:[0-9a-f]{64}', tagged)
    value = tagged[7:]
    path = cache / 'payloads' / 'sha256' / value[:2] / value
    assert not path.is_symlink() and path.stat().st_size == source[size]
    source[field] = str(path)
(stage / 'dit.json').write_text(json.dumps(document, separators=(',', ':')))
print('hybrid dit role budgets rewritten')
PY

"$app" exec --cleanenv --no-home --no-mount hostfs,bind-paths \
    --bind "$cache:$cache:ro" --bind "$stage:$stage:rw" \
    "$image" /opt/ndnsf-di/current/bin/di-prepare-wan-checkpoint \
    --absolute-roles "$stage/dit.json" "$cache" "$stage/dit"

python3 -B - "$batch" "$stage" "$output" "$mode" <<'PY'
import json
import shutil
import sys
from pathlib import Path

batch, stage, output, mode = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]), sys.argv[4]
updated = json.loads((stage / 'dit' / 'catalog.json').read_bytes())
facts = updated.get('preparation_facts') or {}
digest = facts.get('candidate_digest')
assert isinstance(digest, str) and digest.startswith('sha256:')
destination = output / 'dit-hybrid.json'
shutil.copyfile(stage / 'dit' / 'catalog.json', destination)
for steps in (1, 50):
    source = batch / ('%s-%d.json' % (mode, steps))
    document = json.loads(source.read_bytes())
    assert document['generation']['steps'] == steps and document['mode'] == mode
    document['modes'][mode]['dit'].update(catalog=str(destination), candidate_digest=digest)
    (output / ('%s-%d.json' % (mode, steps))).write_text(
        json.dumps(document, sort_keys=True, separators=(',', ':')))
print('hybrid workloads %s-1/%s-50 regenerated' % (mode, mode))
PY

files=()
for candidate in "$output"/*.json; do test -f "$candidate" && files+=("$candidate"); done
sha256sum "${files[@]}" > "$output/sha256.txt"
ls -l "$output"
