#!/usr/bin/env python3
"""Reject run-output roots that can fill a node's system filesystem.

Node-local media differ: an owner may write multi-GB clips, traces and logs, so
the path must be the job-private /tmp tree (or an explicitly allowed project
path), never the node root filesystem or a tmpfs that also hosts SlurmdSpoolDir.
"""

import argparse
import json
import os
import sys

DEFAULT_ALLOWED = ('/tmp/ndnsf-di-', '/project/')


def normalize(path):
    if not path or not path.startswith('/'):
        raise ValueError('output root must be absolute')
    value = os.path.normpath(path)
    if value in ('/', '') or '..' in value.split('/'):
        raise ValueError('output root must be a concrete absolute path')
    return value


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--path', required=True, help='planned run-output root')
    parser.add_argument('--allow', action='append', default=[],
                        help='additional allowed prefix (repeatable)')
    parser.add_argument('--job-bound', action='store_true',
                        help='require the SLURM job id inside the path')
    args = parser.parse_args(argv)
    try:
        path = normalize(args.path)
    except ValueError as error:
        print('RUN_OUTPUT_ROOT_INVALID: ' + str(error), file=sys.stderr)
        return 3
    allowed = DEFAULT_ALLOWED + tuple(prefix for prefix in args.allow)
    if not any(path == prefix.rstrip('/') or path.startswith(prefix) for prefix in allowed):
        print('RUN_OUTPUT_ROOT_POLICY_INVALID', file=sys.stderr)
        return 3
    if args.job_bound:
        job = os.environ.get('SLURM_JOB_ID', '')
        if not job or job not in path:
            print('RUN_OUTPUT_ROOT_JOB_BINDING_MISSING', file=sys.stderr)
            return 3
    print(json.dumps({'status': 'PASS', 'path': path}, sort_keys=True))
    return 0


if __name__ == '__main__':
    sys.exit(main())
