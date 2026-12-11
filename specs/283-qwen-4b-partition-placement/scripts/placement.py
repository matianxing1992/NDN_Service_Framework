#!/usr/bin/env python3
"""RQ3 placement: same-card vs split-across-two-GPUs, host mode."""
import hashlib
import json
import pathlib
import shutil
import subprocess
import time

PREFIX = '/opt/onnxruntime/ndnsf-283'
FIX = pathlib.Path('/home/featurize/NDN/NDNSF/specs/283-qwen-4b-partition-placement/fixtures')
OUT = pathlib.Path('/home/featurize/results/spec283/placement')
REF = json.loads(pathlib.Path(
    '/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']
LAYOUTS = ['pp3-same', 'pp3-split', 'pp4-same', 'pp4-split']


def cli(*args):
    return subprocess.run([f'{PREFIX}/bin/ndnsf-di', *args], capture_output=True, text=True)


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
                done.add(row['layout'])
    for name in LAYOUTS:
        if name in done:
            print('skip', name, flush=True)
            continue
        profile = FIX / name / 'profile.json'
        work = f'/var/lib/spec283/place-{name}'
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
             f'/ndnsf/spec283/place{name.replace("-", "")}'],
            capture_output=True, text=True)
        if prep.returncode != 0:
            print(json.dumps({'layout': name, 'prepareError': (prep.stdout + prep.stderr)[-240:]},
                             sort_keys=True), flush=True)
            continue
        config = f'{work}/deployment.json'
        for label in ('cold', 'warm'):
            start = time.time()
            cli('cluster', 'up', '--config', config, '--timeout', '1200', '--timing')
            record = {'layout': name, 'pass_name': label,
                      'wallSeconds': round(time.time() - start, 1)}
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
