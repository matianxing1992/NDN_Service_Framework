#!/usr/bin/env python3
"""Paired baseline blocks for the materializable Spec 283 layouts (run as root)."""
import json, pathlib, subprocess, time

PREFIX = '/opt/onnxruntime/ndnsf-283/bin/ndnsf-di'
LAYOUTS = ['oneprovider', 'tp3', 'tp4', 'pp3', 'pp4']
BLOCKS = 3
OUT = pathlib.Path('/home/featurize/results/spec283/screen')
REF = json.loads(pathlib.Path('/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']


def cli(*args):
    return subprocess.run([PREFIX, *args], capture_output=True, text=True)


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    results = OUT / 'cells.jsonl'
    for block in range(1, BLOCKS + 1):
        for name in LAYOUTS:
            root = pathlib.Path(f'/var/lib/spec283/{name}')
            config = str(root / 'deployment.json')
            cli('cluster', 'down', '--config', config)
            start = time.time()
            run = cli('cluster', 'up', '--config', config, '--timeout', '900', '--timing')
            wall = time.time() - start
            record = {'layout': name, 'block': block, 'wallSeconds': round(wall, 1)}
            ops = sorted(root.glob('evidence/*/*/operation.json'), key=lambda p: p.stat().st_mtime)
            if ops:
                data = json.loads(ops[-1].read_text())
                req = data.get('requester') or {}
                record.update({'status': data.get('status'), 'failure': data.get('failure'),
                               'exit': req.get('exit_code'),
                               'requesterWall': round(req.get('wall_seconds') or 0, 1)})
            else:
                record['operationError'] = run.stdout[-300:]
            out = root / 'evidence/turn-0-output.json'
            if out.is_file():
                payload = json.loads(out.read_text())
                tokens = payload.get('tokenIds') or []
                record['tokens'] = len(tokens)
                record['mismatch'] = sum(1 for i in range(min(len(tokens), len(REF)))
                                         if tokens[i] != REF[i])
                record['finish'] = payload.get('finishReason')
            with results.open('a') as handle:
                handle.write(json.dumps(record, sort_keys=True) + '\n')
            print(json.dumps(record, sort_keys=True), flush=True)
            cli('cluster', 'down', '--config', config)
            time.sleep(2)


if __name__ == '__main__':
    main()
