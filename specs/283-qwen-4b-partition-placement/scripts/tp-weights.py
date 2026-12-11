#!/usr/bin/env python3
"""Materialize and run the TP weight variants from the frozen Spec 283 plan."""
import hashlib
import json
import pathlib
import shutil
import subprocess
import time

PREFIX = '/opt/onnxruntime/ndnsf-283'
FIX = pathlib.Path('/home/featurize/NDN/NDNSF/specs/283-qwen-4b-partition-placement/fixtures')
OUT = pathlib.Path('/home/featurize/results/spec283/tpweights')
REF = json.loads(pathlib.Path(
    '/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']
VARIANTS = [
    ('tp2-1-2', 2, [1, 2]),
    ('tp2-1-3', 2, [1, 3]),
    ('tp3-1-2-1', 3, [1, 2, 1]),
    ('tp3-1-3-1', 3, [1, 3, 1]),
    ('tp3-1-1-2', 3, [1, 1, 2]),
    ('tp3-3-3-2', 3, [3, 3, 2]),
    ('tp4-1-1-1-2', 4, [1, 1, 1, 2]),
]


def cli(*args):
    return subprocess.run([f'{PREFIX}/bin/ndnsf-di', *args], capture_output=True, text=True)


def build(tag, degree, weights):
    root = FIX / f'tpw-{tag}'
    root.mkdir(exist_ok=True)
    for item in ('recipe.json', 'generation-options.json'):
        shutil.copyfile(FIX / 'tp3' / item, root / item)
    catalog = json.loads((FIX / 'tp3' / 'catalog.json').read_text())
    split = catalog['splitter']
    split['tensor_degrees'] = [degree]
    split['tensor_rank_weights_by_role'] = {'/LLM/Pipeline/Stage/0': weights}
    split['rank_artifact_digests_by_role'] = {'/LLM/Pipeline/Stage/0': [
        'sha256:' + hashlib.sha256(f'{tag}-rank-{rank}'.encode()).hexdigest()
        for rank in range(degree)]}
    split.pop('tensor_equal_alignment', None)
    (root / 'catalog.json').write_text(json.dumps(catalog, indent=1, sort_keys=True) + '\n')
    profile = json.loads((FIX / 'tp3' / 'profile.json').read_text())
    # Natural placement on the two-card host: K=2 one Provider per GPU,
    # K=3 as 2+1, K=4 as 2+2. Same convention as the RQ1 natural table.
    devices = {2: [['0'], ['1']], 3: [['0'], ['0'], ['1']],
               4: [['0'], ['0'], ['1'], ['1']]}[degree]
    profile['providers'] = [
        {'roles': [f'/LLM/Pipeline/Stage/0/Tensor/Rank/{rank}'], 'node': 'local',
         'gpu_devices': devices[rank]} for rank in range(degree)]
    data = (root / 'catalog.json').read_bytes()
    profile['catalog']['bytes'] = len(data)
    profile['catalog']['sha256'] = hashlib.sha256(data).hexdigest()
    (root / 'profile.json').write_text(json.dumps(profile, indent=1, sort_keys=True) + '\n')
    return root / 'profile.json'


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    cells = OUT / 'cells.jsonl'
    done = set()
    if cells.is_file():
        for line in cells.read_text().splitlines():
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if row.get('pass_name') == 'warm' and 'mismatch' in row:
                done.add(row['tag'])
    for tag, degree, weights in VARIANTS:
        if tag in done:
            print('skip', tag, flush=True)
            continue
        profile = build(tag, degree, weights)
        work = f'/var/lib/spec283/tpw-{tag}'
        shutil.rmtree(work, ignore_errors=True)
        prep = subprocess.run(
            ['/usr/bin/python3',
             '/home/featurize/NDN/NDNSF/Experiments/prepare-native-deployment.py',
             '--local-profile-file', str(profile), '--provider-signing', 'ecdsa',
             '--offline', '--prefix', PREFIX,
             '--asset-manifest',
             '/home/featurize/models/qwen3-4b-int4-fp16-v1/asset-manifest.json',
             '--model-cache-dir', '/var/lib/ndnsf-caches/qwen4b-native',
             '--work-root', work, '--namespace',
             f'/ndnsf/spec283/tpw{tag.replace("-", "")}'],
            capture_output=True, text=True)
        base = {'tag': tag, 'degree': degree, 'weights': weights}
        if prep.returncode != 0:
            base['prepareError'] = (prep.stdout + prep.stderr)[-240:]
            cells.open('a').write(json.dumps(base, sort_keys=True) + '\n')
            print(json.dumps(base, sort_keys=True), flush=True)
            continue
        config = f'{work}/deployment.json'
        for label in ('cold', 'warm'):
            start = time.time()
            cli('cluster', 'up', '--config', config, '--timeout', '1200', '--timing')
            record = dict(base, pass_name=label, wallSeconds=round(time.time() - start, 1))
            ops = sorted(pathlib.Path(work).glob('evidence/*/*/operation.json'),
                         key=lambda p: p.stat().st_mtime)
            if ops:
                data = json.loads(ops[-1].read_text())
                req = data.get('requester') or {}
                record.update({'exit': req.get('exit_code'),
                               'requesterWall': round(req.get('wall_seconds') or 0, 1)})
            out = pathlib.Path(work) / 'evidence/turn-0-output.json'
            if out.is_file():
                tokens = json.loads(out.read_text()).get('tokenIds') or []
                record['mismatch'] = sum(1 for i in range(min(len(tokens), len(REF)))
                                         if tokens[i] != REF[i])
            cells.open('a').write(json.dumps(record, sort_keys=True) + '\n')
            print(json.dumps(record, sort_keys=True), flush=True)
            cli('cluster', 'down', '--config', config)


if __name__ == '__main__':
    main()
