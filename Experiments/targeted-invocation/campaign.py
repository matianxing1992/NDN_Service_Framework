#!/usr/bin/env python3
"""Freeze and run exactly the required matched matrix, within the selected campaign budget."""
import argparse
import fcntl
import hashlib
import json
from pathlib import Path
import subprocess
import signal
import sys
import time
from run_minindn import (add_face_options, candidate_identity, check_endpoint_cpus,
                         prepare_tls, prepare_trust_schema, seed_keys)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--workspace', default='/var/tmp/ndnsf-targeted-cp-rsa')
    parser.add_argument('--wire-only', action='store_true')
    parser.add_argument('--four-way', action='store_true')
    parser.add_argument('--arms', nargs=2, choices=['basic', 'targeted'])
    add_face_options(parser)
    args = parser.parse_args()
    check_endpoint_cpus(args, parser)
    if args.arms and (not args.four_way or args.wire_only or len(set(args.arms)) != 2):
        parser.error('use --four-way --arms basic targeted for the NDNSF-only comparison')
    here = Path(__file__).resolve().parent
    root = args.output_dir.resolve()
    root.mkdir(parents=True, exist_ok=False)
    cells = [{'delay_ms': delay, 'loss': loss, 'seed': seed}
             for delay, loss in ([(10, 0)] if args.wire_only else [(1, 0), (10, 0), (50, 0), (10, 1)])
             for seed in range(20301, 20306)]
    sources = list(here.glob('*.cpp')) + list(here.glob('*.hpp')) + list(here.glob('*.py')) + [here / 'wscript']
    if args.four_way:
        sources += list((here.parent / 'NDN_NSC').glob('*.cpp'))
    budget = 10800 if args.four_way else 1800 if args.wire_only else 7200
    workspace = Path(args.workspace).resolve()
    workspace.mkdir(parents=True, exist_ok=True)
    with (workspace / '.active.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        seed = seed_keys(workspace, fixed_root=True)
        trust = root / 'trust-schema.conf'
        prepare_trust_schema(seed, trust)
        candidate = candidate_identity(trust=trust, seed=seed, face_options=args,
                                       tls=prepare_tls(workspace) if args.four_way and not args.arms else None)
    frozen = {'status': 'PARTIAL', 'budget_seconds': budget, 'cells': cells,
              'measurement_family': 'four-way' if args.four_way else 'wire-supplement' if args.wire_only else 'primary',
              'candidate': candidate,
              'start_wall_ns': time.time_ns(), 'bootstrap_seed': 20399,
              'source_sha256': {str(p.resolve()): hashlib.sha256(p.read_bytes()).hexdigest() for p in sources},
              'completed': []}
    if args.arms:
        frozen['arm_scope'] = 'ndnsf-only'
    freeze_path = root / 'campaign.json'
    freeze_path.write_text(json.dumps(frozen, indent=2) + '\n')
    deadline = time.monotonic() + budget
    try:
        for cell in cells:
            for path in sources:
                if hashlib.sha256(path.read_bytes()).hexdigest() != frozen['source_sha256'][str(path.resolve())]:
                    raise RuntimeError('candidate source changed during campaign')
            label = 'd{}-loss{}-b{}'.format(cell['delay_ms'], cell['loss'], cell['seed'])
            command = [sys.executable, str(here / 'run_minindn.py'), '--workspace', args.workspace,
                       '--output-dir', str(root / label), '--delay-ms', str(cell['delay_ms']),
                       '--loss', str(cell['loss']), '--seed', str(cell['seed'])]
            command += ['--expected-candidate', str(freeze_path)]
            if not args.poll_face:
                command.append('--blocking-face')
            if args.endpoint_cpus:
                command += ['--endpoint-cpus', *map(str, args.endpoint_cpus)]
            if args.four_way:
                command.append('--four-way')
                if args.arms:
                    command += ['--arms', *args.arms]
            elif args.wire_only:
                command.append('--wire-only')
            elif cell == {'delay_ms': 10, 'loss': 0, 'seed': 20301}:
                command.append('--isolation')
            with (root / (label + '.log')).open('wb') as log:
                proc = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
                try:
                    code = proc.wait(timeout=max(.1, deadline - time.monotonic()))
                except BaseException:
                    # SIGINT lets the Python cell execute its child/network finally.
                    proc.send_signal(signal.SIGINT)
                    try:
                        proc.wait(timeout=60)
                    except subprocess.TimeoutExpired:
                        proc.kill(); proc.wait()
                    raise
                if code:
                    raise subprocess.CalledProcessError(code, command)
            frozen['completed'].append(label)
            freeze_path.write_text(json.dumps(frozen, indent=2) + '\n')
            print('COMPLETED', label, flush=True)
        frozen['status'] = 'RUN_COMPLETE'
    except Exception as error:
        frozen['first_failure'] = str(error)
        raise
    finally:
        frozen['end_wall_ns'] = time.time_ns()
        freeze_path.write_text(json.dumps(frozen, indent=2) + '\n')


if __name__ == '__main__':
    main()
