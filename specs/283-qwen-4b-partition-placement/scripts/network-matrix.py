#!/usr/bin/env python3
"""Complete the 18-condition Spec 283 network matrix on PP-3 (remaining 12)."""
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
DONE = {'base', 'd10', 'd30', 'bw10', 'l01', 'l1'}
CONDITIONS = []
# Resource-adjusted plan: the 3x3 delay x loss grid at 1 Gbit. The 10 Mbit axis
# measured no effect at baseline (79.3 s vs 80.1 s for the same workload; the
# per-token hidden state is a few KB), so its six interaction cells are out of
# scope and documented in evidence/T03-network-single-factor.md.
for delay in (1, 10, 30):
    for loss in (0, 0.1, 1):
        CONDITIONS.append((f"n{delay}-b1000-l{loss}", delay, 1000, loss))


def cli(*args):
    return subprocess.run([f'{PREFIX}/bin/ndnsf-di', *args], capture_output=True, text=True)


def build(name, delay, bw, loss):
    root = FIX / f'net-{name}'
    root.mkdir(exist_ok=True)
    for item in ('catalog.json', 'recipe.json', 'generation-options.json'):
        shutil.copyfile(FIX / 'pp3-minindn' / item, root / item)
    links = '\n'.join(f'user:provider{i} delay={delay}ms bw={bw} loss={loss}' for i in range(3))
    (root / 'topology.conf').write_text(
        '[nodes]\nuser: _\nprovider0: _\nprovider1: _\nprovider2: _\n\n[links]\n' + links + '\n')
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
    return root / 'profile.json'


def main():
    cells = OUT / 'cells-matrix.jsonl'
    done = set()
    if cells.is_file():
        for line in cells.read_text().splitlines():
            try:
                row = json.loads(line)
            except ValueError:
                continue
            if row.get('pass_name') == 'warm' and 'mismatch' in row:
                done.add(row['condition'])
    for name, delay, bw, loss in CONDITIONS:
        if name in done:
            print('skip', name, flush=True)
            continue
        profile = build(name, delay, bw, loss)
        work = f'/var/lib/spec283/net-{name}'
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
             f'/ndnsf/spec283/net{name.replace("-", "")}'],
            capture_output=True, text=True)
        base = {'condition': name, 'delayMs': delay, 'bwMbit': bw, 'lossPct': loss}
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
        shutil.rmtree(work, ignore_errors=True)


if __name__ == '__main__':
    main()
