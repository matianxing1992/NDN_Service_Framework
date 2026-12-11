#!/usr/bin/env python3
"""Two extra warm blocks for the RQ3 placement comparison (3 blocks total)."""
import json
import pathlib
import subprocess
import time

PREFIX = '/opt/onnxruntime/ndnsf-283'
OUT = pathlib.Path('/home/featurize/results/spec283/placement')
REF = json.loads(pathlib.Path(
    '/home/featurize/results/spec283/reference/turn-0-reference.json').read_text())['tokenIds']
LAYOUTS = ['pp3-same', 'pp3-split', 'pp4-same', 'pp4-split']


def cli(*args):
    return subprocess.run([f'{PREFIX}/bin/ndnsf-di', *args], capture_output=True, text=True)


def main():
    cells = OUT / 'cells-blocks.jsonl'
    for block in (2, 3):
        for name in LAYOUTS:
            work = pathlib.Path(f'/var/lib/spec283/place-{name}')
            config = str(work / 'deployment.json')
            if not work.is_dir():
                print('missing', name, flush=True)
                continue
            cli('cluster', 'down', '--config', config)
            start = time.time()
            cli('cluster', 'up', '--config', config, '--timeout', '1200', '--timing')
            record = {'layout': name, 'block': block,
                      'wallSeconds': round(time.time() - start, 1)}
            ops = sorted(work.glob('evidence/*/*/operation.json'),
                         key=lambda p: p.stat().st_mtime)
            if ops:
                data = json.loads(ops[-1].read_text())
                req = data.get('requester') or {}
                record.update({'exit': req.get('exit_code'),
                               'requesterWall': round(req.get('wall_seconds') or 0, 1)})
            out = work / 'evidence/turn-0-output.json'
            if out.is_file():
                tokens = json.loads(out.read_text()).get('tokenIds') or []
                record['mismatch'] = sum(1 for i in range(min(len(tokens), len(REF)))
                                         if tokens[i] != REF[i])
            cells.open('a').write(json.dumps(record, sort_keys=True) + '\n')
            print(json.dumps(record, sort_keys=True), flush=True)
            cli('cluster', 'down', '--config', config)


if __name__ == '__main__':
    main()
