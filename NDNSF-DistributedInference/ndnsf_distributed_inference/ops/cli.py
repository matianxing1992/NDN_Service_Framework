"""Deployment checks and administration."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys

from .deployment_config import (REPO_BENCHMARK_AUTHENTICATION, REPO_BENCHMARK_FILE_SIZES,
                                REPO_MANIFEST_BENCHMARK_OPTIONS)


def build_parser():
    parser = argparse.ArgumentParser(prog="ndnsf-di")
    sub = parser.add_subparsers(dest="command", required=True)
    cluster = sub.add_parser("cluster")
    commands = cluster.add_subparsers(dest="cluster_command", required=True)
    check = commands.add_parser("check", help="check configuration without launching actors")
    check.add_argument("--config", required=True)
    for name in ('up', 'prepare', 'benchmark-repo', 'status', 'down'):
        command = commands.add_parser(name)
        command.add_argument('--config', required=True)
        command.add_argument('--timeout', type=float, default=1800,
                             help=('bounded operation deadline in seconds (maximum 259200 for '
                                   'MiniNDN inference up, 86400 for MiniNDN/Slurm '
                                   'up/prepare/benchmark-repo or split Wan workstation up, '
                                   'otherwise 3600)'
                                   if name in ('up', 'prepare', 'benchmark-repo') else
                                   'bounded operation deadline in seconds (maximum 3600)'))
        if name in ('up', 'prepare', 'benchmark-repo'):
            command.add_argument('--debug', action='store_true',
                                 help='enable NDN diagnostic logs for this boot')
            command.add_argument('--timing', action='store_true',
                                 help='enable native phase measurements for this boot')
        if name == 'up':
            command.add_argument('--performance-only', action='store_true',
                                 help='measure normal inference with diagnostic collection disabled')
            command.add_argument('--warmup-first-turn', action='store_true',
                                 help='warm fixed MiniNDN Providers before launching the measured Requester')
        if name in ('up', 'benchmark-repo'):
            command.add_argument('--cpu-placement', type=Path,
                                 help='MiniNDN actor-to-CPU JSON (include all managed Providers '
                                      'for inference)')
        if name == 'benchmark-repo':
            command.add_argument('--source', help='publication file or frozen Slurm source recipe path')
            command.add_argument('--file-bytes', type=int, choices=REPO_BENCHMARK_FILE_SIZES,
                                 help='expected file size in both phases, default 500000000')
            command.add_argument('--expected-sha256', required=True)
            command.add_argument('--phase', choices=('write-read', 'write', 'read'),
                                 help='run both phases or use independent local MiniNDN boots')
            command.add_argument('--reference', help='write or read the native original-wire reference')
            command.add_argument('--authentication', choices=(REPO_BENCHMARK_AUTHENTICATION,),
                                 help='packet authentication (manifest is used by default)')
            command.add_argument('--signing-certificate', help='data signing certificate NDN name')
            for flag, (choices, _) in REPO_MANIFEST_BENCHMARK_OPTIONS.items():
                help_text = ('7000 for new files, 8400 only for legacy --phase read'
                             if flag == 'manifest-segment-bytes' else None)
                command.add_argument('--' + flag, choices=choices, help=help_text)
        if name == 'down':
            command.add_argument('--actor', help='stop one managed local Provider; does not save KV state')
    return parser


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if argv[:1] == ['_node']:
        from .node import main as run_node
        return run_node(argv[1:])
    parser = build_parser()
    args = parser.parse_args(argv)
    from .deployment_config import DeploymentConfigError, check_deployment

    try:
        if args.cluster_command == 'check':
            result = check_deployment(args.config)
        else:
            from .cluster import run_cluster
            options = {}
            if args.cluster_command == 'benchmark-repo':
                options['repo_benchmark'] = dict(sha256=args.expected_sha256)
                for field in ('source', 'phase', 'reference', 'file_bytes'):
                    if getattr(args, field) is not None:
                        options['repo_benchmark'][field] = getattr(args, field)
                if args.authentication is not None:
                    options['repo_benchmark']['authentication'] = args.authentication
                if args.signing_certificate is not None:
                    options['repo_benchmark']['signing_certificate'] = args.signing_certificate
                for flag in REPO_MANIFEST_BENCHMARK_OPTIONS:
                    value = getattr(args, flag.replace('-', '_'))
                    if value is not None:
                        options['repo_benchmark'][flag] = value
            if getattr(args, 'cpu_placement', None) is not None:
                from .deployment_config import _read_json
                placement = _read_json(args.cpu_placement)
                if not isinstance(placement, dict):
                    parser.error('--cpu-placement requires an actor-to-CPU mapping')
                # run_cluster takes cpu_placement as its own keyword. Writing it
                # into the (absent) repo_benchmark dict left the inference path with
                # no placement, so --cpu-placement was accepted and silently ignored.
                if args.cluster_command == 'benchmark-repo':
                    options.setdefault('repo_benchmark', {})['cpu_placement'] = placement
                else:
                    options['cpu_placement'] = placement
            if getattr(args, 'actor', None) is not None:
                options['actor_id'] = args.actor
            if getattr(args, 'warmup_first_turn', False):
                options['warmup_first_turn'] = True
            if getattr(args, 'performance_only', False):
                options['performance_only'] = True
            result = run_cluster(args.cluster_command, args.config, args.timeout,
                                 debug=getattr(args, 'debug', False),
                                 timing=getattr(args, 'timing', False), **options)
    except KeyboardInterrupt as error:
        from .trust_resources import describe_failure
        parser.exit(130, describe_failure(error) + '\n')
    except (DeploymentConfigError, RuntimeError, OSError) as error:
        from .trust_resources import describe_failure
        parser.error(describe_failure(error))
    print(json.dumps(result, sort_keys=True))
    if args.cluster_command == 'benchmark-repo':
        from .slurm import SCHEMA as slurm_schema
        if result.get('schema') == slurm_schema:
            return 0 if (result.get('status') == 'COMPLETE' and not result.get('failure') and
                         result.get('execution') == 'REPO_BENCHMARK_COMPLETE' and
                         result.get('actor_cleanup') == 'ZERO' and
                         result.get('operation_stage') == 'STOPPED') else 1
        cleanup = result.get('cleanup', [])
        return 0 if (result.get('status') == 'STOPPED' and not result.get('failure') and
                     result.get('execution') == 'REPO_BENCHMARK_COMPLETE' and cleanup and
                     all(row.get('status') == 'ZERO' and row.get('forced') is False
                         for row in cleanup)) else 1
    if args.cluster_command == 'prepare':
        return 0 if result.get('status') == 'PREPARED' and not result.get('failure') else 1
    return 0 if (args.cluster_command not in ('up', 'prepare') or not result.get('failure')) and result.get('status') in {
        'CONFIGURATION_CHECKED', 'COMPLETE', 'PREPARED', 'STOPPED', 'ABSENT', 'SERVICES_READY',
        'ACTOR_STOPPED'} else 1


if __name__ == "__main__":
    raise SystemExit(main())
