#!/usr/bin/env python3
"""Spec 283 network sensitivity: regenerate topology per condition and run PP-3."""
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
CONDITIONS = [('base', 1, 1000, 0), ('d10', 10, 1000, 0), ('d30', 30, 1000, 0),
              ('bw10', 1, 10, 0), ('l01', 1, 1000, 0.1), ('l1', 1, 1000, 1)]


def cli(*args):
    return subprocess.run([f'{PREFIX}/bin/ndnsf-di', *args], capture_output=True, text=True)


def build(condition, delay, bw, loss):
    name = f'net-{condition}'
    root = FIX / name
    root.mkdir(exist_ok=True)
    for item in ('catalog.json', 'recipe.json', 'generation-options.json'):
        shutil.copyfile(FIX / 'pp3-minindn' / item, root / item)
    links = '\n'.join(f'user:provider{i} delay={delay}ms bw={bw} loss={loss}' for i in range(3))
    topology = ('[nodes]\nuser: _\nprovider0: _\nprovider1: _\nprovider2: _\n\n[links]\n'
                + links + '\n')
    (root / 'topology.conf').write_text(topology)
    blob = (root / 'topology.conf').read_bytes()
    profile = json.loads((FIX / 'pp3-minindn' / 'profile.json').read_text())
    profile['platform']['topology'] = {'path': 'topology.conf', 'bytes': len(blob),
                                       'sha256': hashlib.sha256(blob).hexdigest()}
    for key, item in (('catalog', 'catalog.json'), ('assetRecipe', 'recipe.json'),
                      ('generationOptions', 'generation-options.json')):
        data = (root / item).read_bytes()
        profile[key]['bytes'] = len(data)
        profile[key]['sha256'] = hashlib.sha256(data).hexdigest()
    (root / 'profile.json').write_text(json.dumps(profile, indent=1, sort_keys=True) + '\n')
    return root / 'profile.json', name


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    cells = OUT / 'cells.jsonl'
    for condition, delay, bw, loss in CONDITIONS:
        profile, name = build(condition, delay, bw, loss)
        work = f'/var/lib/spec283/{name}'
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
             f'/ndnsf/spec283/{name.replace("-", "")}'],
            capture_output=True, text=True)
        record = {'condition': condition, 'delayMs': delay, 'bwMbit': bw, 'lossPct': loss}
        if prep.returncode != 0:
            record['prepareError'] = (prep.stdout + prep.stderr)[-300:]
            cells.open('a').write(json.dumps(record, sort_keys=True) + '\n')
            print(json.dumps(record, sort_keys=True), flush=True)
            continue
        config = f'{work}/deployment.json'
        start = time.time()
        cli('cluster', 'up', '--config', config, '--timeout', '1200', '--timing')
        record['wallSeconds'] = round(time.time() - start, 1)
        ops = sorted(pathlib.Path(work).glob('evidence/*/*/operation.json'),
                     key=lambda p: p.stat().st_mtime)
        if ops:
            data = json.loads(ops[-1].read_text())
            req = data.get('requester') or {}
            record.update({'status': data.get('status'), 'exit': req.get('exit_code'),
                           'requesterWall': round(req.get('wall_seconds') or 0, 1)})
        out = pathlib.Path(work) / 'evidence/turn-0-output.json'
        if out.is_file():
            payload = json.loads(out.read_text())
            tokens = payload.get('tokenIds') or []
            record['tokens'] = len(tokens)
            record['mismatch'] = sum(1 for i in range(min(len(tokens), len(REF)))
                                     if tokens[i] != REF[i])
        cells.open('a').write(json.dumps(record, sort_keys=True) + '\n')
        print(json.dumps(record, sort_keys=True), flush=True)
        cli('cluster', 'down', '--config', config)


if __name__ == '__main__':
    main()
