#!/usr/bin/env python3
"""PP-3/PP-4 extreme seed cuts, per-token measurement (natural placement)."""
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
OUT = pathlib.Path('/home/featurize/results/spec283/ppseeds')
REF = json.loads(pathlib.Path(
    '/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']
LAYOUT = runpy.run_path('/home/featurize/NDN/NDNSF/Experiments/qwen_catalog_layout.py')
SEEDS = [
    ('pp3-1-1-34', [[0, 1], [1, 2], [2, 36]], [['0'], ['0'], ['1']]),
    ('pp3-1-17-18', [[0, 1], [1, 18], [18, 36]], [['0'], ['0'], ['1']]),
    ('pp4-1-1-1-33', [[0, 1], [1, 2], [2, 3], [3, 36]], [['0'], ['0'], ['1'], ['1']]),
    ('pp4-1-11-12-12', [[0, 1], [1, 12], [12, 24], [24, 36]], [['0'], ['0'], ['1'], ['1']]),
]


def cli(*args):
    return subprocess.run([f'{PREFIX}/bin/ndnsf-di', *args], capture_output=True, text=True)


def layer_of(key):
    match = re.search(r'\.(\d+)$', key)
    return int(match.group(1)) if match else None


def build(tag, ranges, devices):
    root = FIX / tag
    root.mkdir(exist_ok=True)
    for item in ('recipe.json', 'generation-options.json'):
        shutil.copyfile(FIX / 'oneprovider' / item, root / item)
    base = json.loads((FIX / 'oneprovider' / 'catalog.json').read_text())
    catalog = LAYOUT['derive_catalog'](base, {'kind': 'pipeline', 'layer_ranges': ranges})
    split = catalog['splitter']
    for field in ('state_inputs', 'state_outputs'):
        merged = {}
        for value in (catalog.get(field) or {}).values():
            merged.update(value)
        catalog[field] = {
            role: {k: v for k, v in merged.items()
                   if layer_of(k) is not None and begin <= layer_of(k) < end}
            for role, (begin, end) in zip(split['roles'], ranges)}
    (root / 'catalog.json').write_text(json.dumps(catalog, indent=1, sort_keys=True) + '\n')
    profile = json.loads((FIX / 'oneprovider' / 'profile.json').read_text())
    profile['providers'] = [
        {'roles': [role], 'node': 'local', 'gpu_devices': devices[index]}
        for index, role in enumerate(split['roles'])]
    data = (root / 'catalog.json').read_bytes()
    profile['catalog']['bytes'] = len(data)
    profile['catalog']['sha256'] = hashlib.sha256(data).hexdigest()
    (root / 'profile.json').write_text(json.dumps(profile, indent=1, sort_keys=True) + '\n')
    return root / 'profile.json'


def token_gap(boot):
    log = boot / 'requester.log'
    if not log.is_file():
        return None
    tokens = []
    for line in log.read_text(errors='replace').splitlines():
        match = re.match(r'^([0-9]+\.[0-9]+)\s+WARN.*component=di-cli '
                         r'executionRole=requester phase=tokenReceived', line)
        if match:
            tokens.append(float(match.group(1)))
    groups, current = [], []
    for token in tokens:
        if current and token - current[-1] > 5:
            groups.append(current); current = []
        current.append(token)
    if current:
        groups.append(current)
    groups = [group for group in groups if len(group) >= 3]
    if not groups:
        return None
    group = groups[0]
    gaps = [b - a for a, b in zip(group, group[1:])]
    return {'tokens': len(group), 'median_gap_ms': round(sorted(gaps)[len(gaps) // 2] * 1000),
            'total_s': round(group[-1] - group[0], 2)}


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
    for tag, ranges, devices in SEEDS:
        if tag in done:
            print('skip', tag, flush=True)
            continue
        profile = build(tag, ranges, devices)
        work = f'/var/lib/spec283/seed-{tag}'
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
             f'/ndnsf/spec283/seed{tag.replace("-", "")}'],
            capture_output=True, text=True)
        record = {'tag': tag, 'ranges': ranges}
        if prep.returncode != 0:
            record['prepareError'] = (prep.stdout + prep.stderr)[-240:]
            cells.open('a').write(json.dumps(record, sort_keys=True) + '\n')
            print(json.dumps(record, sort_keys=True), flush=True)
            continue
        config = f'{work}/deployment.json'
        for label in ('cold', 'warm'):
            start = time.time()
            cli('cluster', 'up', '--config', config, '--timeout', '1200', '--timing')
            entry = dict(record, pass_name=label, wallSeconds=round(time.time() - start, 1))
            ops = sorted(pathlib.Path(work).glob('evidence/*/*/operation.json'),
                         key=lambda p: p.stat().st_mtime)
            if ops:
                data = json.loads(ops[-1].read_text())
                req = data.get('requester') or {}
                entry.update({'exit': req.get('exit_code'),
                              'requesterWall': round(req.get('wall_seconds') or 0, 1)})
            out = pathlib.Path(work) / 'evidence/turn-0-output.json'
            if out.is_file():
                tokens = json.loads(out.read_text()).get('tokenIds') or []
                entry['mismatch'] = sum(1 for i in range(min(len(tokens), len(REF)))
                                        if tokens[i] != REF[i])
            boots = sorted(pathlib.Path(work).glob('evidence/*/*'),
                           key=lambda p: p.stat().st_mtime)
            if boots:
                entry['per_token'] = token_gap(boots[-1])
            cells.open('a').write(json.dumps(entry, sort_keys=True) + '\n')
            print(json.dumps(entry, sort_keys=True), flush=True)
            cli('cluster', 'down', '--config', config)


if __name__ == '__main__':
    main()
