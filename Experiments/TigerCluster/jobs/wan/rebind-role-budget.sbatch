#!/bin/bash
# Rebind Wan 5B role memory budgets and regenerate prepared catalogs/workloads.
#
# Usage:
#   sbatch rebind-role-budget.sbatch LAYOUT FROZEN_DIR CACHE_ROOT IMAGE OUT_DIR [WEIGHT_GIB]
#
# LAYOUT is pp (the frozen pipeline currently ships pp catalogs). FROZEN_DIR is
# a frozen pipeline directory with catalogs/, assets/ and graphs/. CACHE_ROOT is
# the project payload cache or a read-only copy staged for this job. IMAGE must
# provide /opt/ndnsf-di/current/bin/di-prepare-wan-checkpoint. The output directory is
# usable directly as prepare-wan-video-run.py --checkpoint-workload input.
set -euo pipefail
umask 077
layout=${1:?layout (pp)}
frozen=${2:?frozen pipeline directory}
cache=${3:?payload cache under /project or a job-local staged copy}
image=${4:?projection image with di-prepare-wan-checkpoint}
output=${5:?output directory}
weight_gib=${6:-18}
app=${APPTAINER:-/home/tma1/.local/opt/apptainer-1.5.3-spec217/bin/apptainer}

test -d "$frozen/catalogs" && test -d "$cache/payloads" && test -f "$image"
case "$layout" in pp) ;; *) echo "unsupported layout: $layout" >&2; exit 2 ;; esac
case "$weight_gib" in ''|*[!0-9]*) echo "weight_gib must be an integer" >&2; exit 2 ;; esac
test "$weight_gib" -ge 1 && test "$weight_gib" -le 64

mkdir -m 700 "$output"
exec >"$output/prepare.log" 2>&1
stage=$(mktemp -d "/tmp/ndnsf-di-role-budget-${SLURM_JOB_ID:-manual}.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
mkdir -m 700 "$stage/apptainer-tmp"
export APPTAINER_DISABLE_CACHE=true
export APPTAINER_TMPDIR="$stage/apptainer-tmp"
unset APPTAINER_CACHEDIR
findmnt -T "$stage" -o TARGET,SOURCE,FSTYPE
df -B1 "$stage"

python3 -B - "$frozen" "$cache" "$stage" "$weight_gib" <<'PY'
import json
import re
import sys
from pathlib import Path

frozen, cache, stage = map(Path, sys.argv[1:4])
weight = int(sys.argv[4]) << 30
for component in ('umt5', 'dit'):
    document = json.loads((frozen / 'catalogs' / (component + '-pp.json')).read_bytes())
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
    (stage / (component + '.json')).write_text(
        json.dumps(document, separators=(',', ':')))
print('role budgets rewritten; graph, layout and initializers unchanged')
PY

for component in umt5 dit; do
    "$app" exec --cleanenv --no-home --no-mount hostfs,bind-paths \
        --bind "$cache:$cache:ro" --bind "$stage:$stage:rw" \
        "$image" /opt/ndnsf-di/current/bin/di-prepare-wan-checkpoint \
        --absolute-roles "$stage/$component.json" "$cache" "$stage/$component"
done

python3 -B - "$frozen" "$stage" "$output" <<'PY'
import hashlib
import json
import shutil
import sys
from pathlib import Path

frozen, stage, output = map(Path, sys.argv[1:4])
catalogs = {}
for component in ('umt5', 'dit'):
    updated = json.loads((stage / component / 'catalog.json').read_bytes())
    facts = updated.get('preparation_facts') or {}
    digest = facts.get('candidate_digest')
    assert isinstance(digest, str) and digest.startswith('sha256:'), component
    destination = output / (component + '-pp.json')
    shutil.copyfile(stage / component / 'catalog.json', destination)
    catalogs[component] = (str(destination), digest)
for steps in (1, 50):
    source = frozen / ('pp-%d.json' % steps)
    document = json.loads(source.read_bytes())
    assert document['generation']['steps'] == steps and document['mode'] == 'pp'
    for component, (catalog, digest) in catalogs.items():
        document['modes']['pp'][component].update(
            catalog=catalog, candidate_digest=digest)
    (output / ('pp-%d.json' % steps)).write_text(
        json.dumps(document, sort_keys=True, separators=(',', ':')))
print('workloads regenerated with rebound catalogs')
PY

sha256sum "$output"/{umt5-pp,dit-pp,pp-1,pp-50}.json > "$output/sha256.txt"
printf 'rebound role budget: weight=%s GiB layout=%s\n' "$weight_gib" "$layout"
