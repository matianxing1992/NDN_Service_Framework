#!/usr/bin/env python3
"""OneProvider controls for each Spec 283 network condition (same links)."""
import hashlib
import json
import pathlib
import shutil
import subprocess
import time

PREFIX = '/opt/onnxruntime/ndnsf-283'
FIX = pathlib.Path('/home/featurize/NDN/NDNSF/specs/283-qwen-4b-partition-placement/fixtures')
OUT = pathlib.Path('/home/featurize/results/spec283/network')
REF = json.loads(pathlib.Path(
    '/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']
CONDITIONS = [(f'n{delay}-b1000-l{loss}', delay, loss)
              for delay in (1, 10, 30) for loss in (0, 0.1, 1)]


def cli(*args):
    return subprocess.run([f'{PREFIX}/bin/ndnsf-di', *args], capture_output=True, text=True)


def build(name):
    src = FIX / f'net-{name}'
    root = FIX / f'net-{name}-one'
    root.mkdir(exist_ok=True)
    for item in ('catalog.json', 'recipe.json', 'generation-options.json'):
        shutil.copyfile(FIX / 'oneprovider' / item, root / item)
    shutil.copyfile(src / 'topology.conf', root / 'topology.conf')
    blob = (root / 'topology.conf').read_bytes()
    profile = json.loads((FIX / 'oneprovider' / 'profile.json').read_text())
    profile['platform'] = {
        'kind': 'minindn',
        'topology': {'path': 'topology.conf', 'bytes': len(blob),
                     'sha256': hashlib.sha256(blob).hexdigest()},
        'default_node': 'user',
        'actor_nodes': {'controller': 'user', 'authority': 'user', 'requester': 'user'}}
    profile['providers'] = [{'roles': ['/LLM/Pipeline/Stage/0'],
                             'node': 'provider0', 'gpu_devices': ['0']}]
    profile['nodes'] = [{'id': 'user', 'host': 'user', 'cpus': 4, 'gpu_devices': []},
                        {'id': 'provider0', 'host': 'provider0', 'cpus': 3,
                         'gpu_devices': ['0']},
                        {'id': 'provider1', 'host': 'provider1', 'cpus': 2, 'gpu_devices': []},
                        {'id': 'provider2', 'host': 'provider2', 'cpus': 2, 'gpu_devices': []}]
    profile['allowSharing'] = True
    for key, item in (('catalog', 'catalog.json'), ('assetRecipe', 'recipe.json'),
                      ('generationOptions', 'generation-options.json')):
        data = (root / item).read_bytes()
        profile[key]['bytes'] = len(data)
        profile[key]['sha256'] = hashlib.sha256(data).hexdigest()
    (root / 'profile.json').write_text(json.dumps(profile, indent=1, sort_keys=True) + '\n')
    return root / 'profile.json'


def main():
    cells = OUT / 'cells-oneprovider.jsonl'
    done = set()
    if cells.is_file():
        for line in cells.read_text().splitlines():
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if row.get('pass_name') == 'warm' and 'mismatch' in row:
                done.add(row['condition'])
    for name, delay, loss in CONDITIONS:
        if name in done:
            print('skip', name, flush=True)
            continue
        profile = build(name)
        work = f'/var/lib/spec283/one-{name}'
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
             f'/ndnsf/spec283/one{name.replace("-", "")}'],
            capture_output=True, text=True)
        base = {'condition': name, 'layout': 'oneprovider', 'delayMs': delay, 'lossPct': loss}
        if prep.returncode != 0:
            base['prepareError'] = (prep.stdout + prep.stderr)[-300:]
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
