#!/usr/bin/env python3
"""PP-2 cut sweep for Spec 283: sample cuts across the 36 layers."""
import hashlib
import json
import pathlib
import re
import shutil
import subprocess
import time
import runpy

PREFIX = '/opt/onnxruntime/ndnsf-283'
FIX = pathlib.Path('/home/featurize/NDN/NDNSF/specs/283-qwen-4b-partition-placement/fixtures')
OUT = pathlib.Path('/home/featurize/results/spec283/pp2')
REF = json.loads(pathlib.Path(
    '/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']
CUTS = [1, 6, 12, 18, 24, 30, 35]
LAYOUT = runpy.run_path('/home/featurize/NDN/NDNSF/Experiments/qwen_catalog_layout.py')


def cli(*args):
    return subprocess.run([f'{PREFIX}/bin/ndnsf-di', *args], capture_output=True, text=True)


def layer_of(key):
    match = re.search(r'\.(\d+)$', key)
    return int(match.group(1)) if match else None


def build(cut):
    root = FIX / f'pp2-{cut}'
    root.mkdir(exist_ok=True)
    for item in ('recipe.json', 'generation-options.json'):
        shutil.copyfile(FIX / 'oneprovider' / item, root / item)
    base = json.loads((FIX / 'oneprovider' / 'catalog.json').read_text())
    catalog = LAYOUT['derive_catalog'](base, {'kind': 'pipeline',
                                              'layer_ranges': [[0, cut], [cut, 36]]})
    split = catalog['splitter']
    roles = split['roles']
    for field in ('state_inputs', 'state_outputs'):
        bindings = catalog.get(field) or {}
        merged = {}
        for value in bindings.values():
            merged.update(value)
        catalog[field] = {
            role: {k: v for k, v in merged.items()
                   if layer_of(k) is not None and begin <= layer_of(k) < end}
            for role, (begin, end) in zip(roles, split['layer_ranges'])}
    (root / 'catalog.json').write_text(json.dumps(catalog, indent=1, sort_keys=True) + '\n')
    profile = json.loads((FIX / 'oneprovider' / 'profile.json').read_text())
    profile['providers'] = [
        {'roles': [roles[0]], 'node': 'local', 'gpu_devices': ['0']},
        {'roles': [roles[1]], 'node': 'local', 'gpu_devices': ['1']}]
    data = (root / 'catalog.json').read_bytes()
    profile['catalog']['bytes'] = len(data)
    profile['catalog']['sha256'] = hashlib.sha256(data).hexdigest()
    (root / 'profile.json').write_text(json.dumps(profile, indent=1, sort_keys=True) + '\n')
    return root / 'profile.json'


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    cells = OUT / 'cuts.jsonl'
    done = set()
    if cells.is_file():
        for line in cells.read_text().splitlines():
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if row.get('pass_name') == 'warm' and 'mismatch' in row:
                done.add(row['cut'])
    for cut in CUTS:
        if cut in done:
            print('skip', cut, flush=True)
            continue
        profile = build(cut)
        work = f'/var/lib/spec283/pp2cut-{cut}'
        shutil.rmtree(work, ignore_errors=True)
        prep = subprocess.run(
            ['/usr/bin/python3',
             '/home/featurize/NDN/NDNSF/Experiments/prepare-native-deployment.py',
             '--local-profile-file', str(profile), '--provider-signing', 'ecdsa',
             '--offline', '--prefix', PREFIX,
             '--asset-manifest',
             '/home/featurize/models/qwen3-4b-int4-fp16-v1/asset-manifest.json',
             '--model-cache-dir', '/var/lib/ndnsf-caches/qwen4b-native',
             '--work-root', work, '--namespace', f'/ndnsf/spec283/pp2c{cut}'],
            capture_output=True, text=True)
        base = {'cut': cut}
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
