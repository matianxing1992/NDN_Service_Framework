#!/usr/bin/env python3
"""Run MiniNDN full-network LLM layout comparisons."""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import os
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path
from typing import Any


REPO = Path(__file__).resolve().parents[4]
HARNESS = REPO / "Experiments/NDNSF_DI_NativeTracer_Minindn.py"
CAMPAIGN_PROFILE_FIELDS = {
    "out": "out_root",
    "llm_planner_mode": "modes",
    "provider_check_timeout": "provider_check_timeout",
    "role_execution_delay_ms": "role_execution_delay_ms",
    "llm_stage_execution_delay_scale": "stage_execution_delay_scale",
    "target_rps": "target_rps",
    "open_loop_duration_s": "open_loop_duration_s",
    "open_loop_driver_mode": "open_loop_driver_mode",
    "submission_spacing_ms": "submission_spacing_ms",
    "runtime_v1_context_tokens": "runtime_v1_context_tokens",
    "runtime_v1_generated_tokens": "runtime_v1_generated_tokens",
    "runtime_v1_prefix_id": "runtime_v1_prefix_id",
    "core_trace": "core_trace",
}


def load_json_file(path: str) -> dict[str, Any]:
    if not path:
        return {}
    with Path(path).expanduser().open(encoding="utf-8") as fh:
        return json.load(fh)


def native_tracer_section(payload: dict[str, Any]) -> dict[str, Any]:
    profile = payload.get("profile") if isinstance(payload.get("profile"), dict) else payload
    distributed = profile.get("distributed_inference", {})
    native = distributed.get("native_tracer", {})
    if not isinstance(native, dict):
        return {}
    return native if native.get("enabled", False) else {}


def runtime_profile_defaults(runtime_profile: str, runtime_resolved: str) -> dict[str, Any]:
    defaults: dict[str, Any] = {}
    for source in [runtime_profile, runtime_resolved]:
        section = native_tracer_section(load_json_file(source))
        for key, dest in CAMPAIGN_PROFILE_FIELDS.items():
            if key not in section:
                continue
            value = section[key]
            if dest == "out_root":
                defaults[dest] = str(Path(str(value)) / "campaign")
            elif dest == "modes":
                defaults[dest] = str(value)
            else:
                defaults[dest] = value
    return defaults


def percentile_nearest_rank(values: list[float], percentile: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    rank = max(1, math.ceil((percentile / 100.0) * len(ordered)))
    return ordered[min(rank, len(ordered)) - 1]


def write_csv(path: Path, rows: list[dict[str, Any]]) -> None:
    if not rows:
        raise RuntimeError("cannot write empty campaign CSV")
    with path.open("w", encoding="utf-8", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)


def file_digest(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def native_cases(path: Path, *, require_assignments=False):
    from ndnsf_di_launcher import _bind_package_root
    _bind_package_root()
    from ndnsf_distributed_inference.ops.cluster import _locator
    from ndnsf_distributed_inference.ops.deployment_config import load_deployment

    cases = json.loads(path.read_bytes())
    if not isinstance(cases, list) or not cases:
        raise ValueError('expected a nonempty list of native campaign cases')
    deployments = set()
    case_outputs = set()
    for case in cases:
        if not isinstance(case, dict) or set(case) - {
                'mode', 'workload', 'deployment', 'expected_outputs', 'allow_drops',
                'expected_providers_by_role', 'expected_rejections', 'provider_stop'}:
            raise ValueError('unknown native campaign case fields')
        if not all(isinstance(case.get(key), str) and case[key]
                   for key in ('mode', 'workload', 'deployment')):
            raise ValueError('each case requires mode, workload and deployment')
        if type(case.get('allow_drops', False)) is not bool:
            raise ValueError('allow_drops must be boolean')
        deployment = (path.parent / case['deployment']).resolve(strict=True)
        config = load_deployment(deployment)
        providers = {actor['id']: (actor['identity'], actor['parameters'].get('statistics-file'))
                     for actor in config['actors']
                     if actor['kind'] == 'provider' and not actor['external']}
        expected_providers = case.get('expected_providers_by_role')
        if (require_assignments or 'expected_providers_by_role' in case) and (
                not isinstance(expected_providers, dict) or not expected_providers or any(
                    not role or not isinstance(provider, str) or
                    not any(identity == provider for identity, _ in providers.values())
                    for role, provider in expected_providers.items())):
            raise ValueError('expected_providers_by_role must name managed Providers')
        requester = config['requester']
        workload = requester['request'].get('workload')
        if config['platform']['kind'] != 'minindn' or not workload:
            raise ValueError(f'expected a native MiniNDN workload: {deployment}')
        turns = requester['turns']
        expected = case.get('expected_outputs')
        if not isinstance(expected, list) or not turns or len(expected) != len(turns):
            raise ValueError('one independent expected output is required for each turn')
        rejections = case.get('expected_rejections', {})
        if not isinstance(rejections, dict) or set(rejections) != {
                str(index) for index, value in enumerate(expected, 1) if value is None}:
            raise ValueError('only turns with an expected rejection may omit the output reference')
        if any(not isinstance(reason, dict) or set(reason) != {
                'code', 'boundary', 'message_contains'} or
                not all(isinstance(value, str) and value for value in reason.values())
                for reason in rejections.values()):
            raise ValueError('expected rejections require code, boundary and message_contains')
        if 'provider_stop' in case:
            stop = case['provider_stop']
            if not isinstance(stop, dict) or set(stop) != {'actor', 'request_index'} or (
                    not isinstance(stop['actor'], str) or stop['actor'] not in providers or
                    type(stop['request_index']) is not int or
                    str(stop['request_index']) not in rejections):
                raise ValueError('Provider stop requires a managed actor and an expected rejection')
        outputs = [Path(turn['output_file']) for turn in turns]
        requester_actor = next(actor for actor in config['actors'] if actor['kind'] == 'requester')
        requester_statistics = requester.get('statistics_file')
        statistics = [requester_statistics, *(path for _, path in providers.values())]
        destination = outputs + [Path(path) for path in statistics if path]
        if len(set(destination)) != len(destination) or case_outputs.intersection(destination) or (
                any(item.exists() for item in destination)):
            raise ValueError('native campaign results and statistics must be fresh and distinct')
        _, operation = _locator(deployment)
        state = operation / 'state.json'
        if state.exists() or state in deployments:
            raise ValueError('each campaign run requires a fresh deployment identity')
        case_outputs.update(destination)
        deployments.add(state)
        yield (case, deployment, workload, state, outputs,
               (requester_actor['id'], requester_statistics), providers,
               [file_digest(path.parent / reference) if reference is not None else None
                for reference in expected])


def read_role_assignments(evidence, providers, successes):
    plans = {item['requestId']: item['planDigest'] for item in successes}
    assignments = {request_id: {} for request_id in plans}
    for actor_id, (identity, custom_statistics) in providers.items():
        path = Path(custom_statistics) if custom_statistics else evidence / f'{actor_id}-statistics.jsonl'
        with path.open(encoding='utf-8') as stream:
            for line in stream:
                record = json.loads(line)
                request_id = record.get('requestId')
                if record.get('type') != 'request' or request_id not in plans or (
                        record['planDigest'] != plans[request_id] or not record['completionAdmitted']):
                    continue
                if record['provider'] != identity or record['role'] in assignments[request_id]:
                    raise ValueError('Provider completion receipt has an invalid identity or role')
                assignments[request_id][record['role']] = identity
    return assignments


def stop_running_provider(child, deployment, state_path, requester_actor, trigger, timeout):
    from ndnsf_distributed_inference.ops.cluster import _read_state, run_cluster

    marker = 'NDNSF_DI_NATIVE_TRACER_USER_SUBMIT '
    stage = re.compile(r'NDNSF_DI_PROVIDER_STAGE stage=RUNNER_READY\b.*?\brequestId=(\S+)')
    actor_id, index = trigger['actor'], trigger['request_index']
    deadline = time.monotonic() + timeout
    request_id = None
    while child.poll() is None and time.monotonic() < deadline:
        state = _read_state(state_path.parent)
        if state and state['status'] == 'REQUEST_RUNNING':
            evidence = Path(state['evidence_root'])
            try:
                if request_id is None:
                    with (evidence / f'{requester_actor}.log').open(encoding='utf-8') as stream:
                        for line in stream:
                            if not line.startswith(marker) or not line.endswith('\n'):
                                continue
                            event = json.loads(line[len(marker):])
                            if event['requestIndex'] == index:
                                request_id = event['requestId']
                                break
                with (evidence / f'{actor_id}.log').open(encoding='utf-8') as stream:
                    ready = request_id is not None and any(
                        match.group(1) == request_id for line in stream
                        for match in stage.finditer(line))
            except FileNotFoundError:
                pass
            else:
                if ready:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise ValueError('Provider stop reached its observation deadline')
                    proof = run_cluster('down', str(deployment), remaining, actor_id=actor_id)
                    if proof['status'] != 'ACTOR_STOPPED' or proof['boot_id'] != state['boot_id']:
                        raise ValueError('Provider stop does not match the observed deployment')
                    return {'actor': actor_id, 'requestId': request_id, 'stage': 'RUNNER_READY',
                            'receipt': proof}
        time.sleep(0.05)
    raise ValueError('Provider stop did not observe the specified native request at RUNNER_READY')


def run_case(case, deployment, workload, state_path, outputs, requester, providers, expected, *,
             log, timeout):
    command = [sys.executable, str(HARNESS), 'native-workload', 'run',
               '--deployment', str(deployment), '--timeout', str(timeout)]
    if 'provider_stop' in case:
        command.append('--timing')
    operator_stop = None
    stop_error = None
    with log.open('w', encoding='utf-8') as stream, subprocess.Popen(
            command, cwd=REPO, stdout=stream, stderr=subprocess.STDOUT) as child:
        if 'provider_stop' in case:
            try:
                operator_stop = stop_running_provider(
                    child, deployment, state_path, requester[0], case['provider_stop'], timeout)
            except (OSError, RuntimeError, ValueError) as error:
                stop_error = str(error)
        returncode = child.wait()
    row = {'mode': case['mode'], 'workload': case['workload'], 'deployment': str(deployment),
           'status': 'FAILURE', 'failureReason': '', 'harnessReturncode': returncode,
           'scheduledRequestCount': len(outputs), 'submittedCount': None, 'successCount': None,
           'failureCount': None, 'localBackpressureCount': None,
           'concurrency': workload['concurrency'], 'driverMode': workload['mode'],
           'intervalMs': workload.get('interval_ms', 0),
           'makespanMs': None, 'throughputRps': None, 'meanMs': None,
           'p50Ms': None, 'p95Ms': None, 'planDigests': [], 'configurationSha256': None,
           'state': str(state_path), 'log': str(log), 'assignmentsByRequest': {},
           'confirmedRejections': {}, 'closeoutReturncode': None, 'operatorStop': operator_stop,
           'operatorStopError': stop_error, 'nativeFailure': None}
    row['targetRps'] = (1000 / row['intervalMs']
                        if workload['mode'] == 'open-loop' and row['intervalMs'] else None)
    try:
        state = json.loads(state_path.read_bytes())
        row['configurationSha256'] = state['configuration_sha256']
        row['nativeFailure'] = state.get('failure')
        if state.get('needs_closeout') or state.get('status') != 'STOPPED':
            down = [*command[:3], 'down', '--deployment', str(deployment), '--timeout', str(timeout)]
            with log.open('a', encoding='utf-8') as stream:
                closeout = subprocess.run(down, cwd=REPO, stdout=stream,
                                          stderr=subprocess.STDOUT, check=False)
            row['closeoutReturncode'] = closeout.returncode
            state = json.loads(state_path.read_bytes())
            if closeout.returncode:
                raise ValueError('native deployment closeout failed')
        evidence = Path(state['evidence_root'])
        actor_id, custom_statistics = requester
        statistics_path = (Path(custom_statistics) if custom_statistics
                           else evidence / f'{actor_id}-statistics.jsonl')
        with statistics_path.open(encoding='utf-8') as stream:
            requests = [json.loads(line) for line in stream]
        requests = [item for item in requests if item['type'] == 'workload-request']
        by_index = {item['requestIndex']: item for item in requests}
        if len(requests) != len(outputs) or set(by_index) != set(range(1, len(outputs) + 1)):
            raise ValueError('missing or duplicate native workload receipts')
        if any((item['mode'], item['concurrency'], item['requestCount']) !=
               (workload['mode'], workload['concurrency'], len(outputs)) for item in requests):
            raise ValueError('native workload receipts differ from the configured schedule')
        submitted = [item for item in requests if item.get('requestId')]
        if len({item['requestId'] for item in submitted}) != len(submitted):
            raise ValueError('duplicate native request IDs')
        successes = [item for item in requests if item['status'] == 'executed']
        failed = [item for item in requests if item['status'] == 'failed']
        dropped = [item for item in requests if item['status'] == 'dropped']
        if len(successes) + len(failed) + len(dropped) != len(requests):
            raise ValueError('unexpected native workload status')
        row.update(submittedCount=len(submitted), successCount=len(successes),
                   failureCount=len(failed), localBackpressureCount=len(dropped),
                   planDigests=sorted({item['planDigest'] for item in successes}))
        if stop_error:
            raise ValueError(stop_error)
        if operator_stop and by_index[case['provider_stop']['request_index']]['requestId'] != (
                operator_stop['requestId']):
            raise ValueError('Provider stop and terminal receipt identify different requests')
        if successes:
            latency = [item['elapsedMs'] for item in successes]
            end = max(item['submittedMs'] + item['elapsedMs'] for item in submitted)
            makespan = end - min(item['submittedMs'] for item in submitted)
            if makespan > 0:
                row.update(makespanMs=makespan, throughputRps=1000 * len(successes) / makespan)
            row.update(meanMs=statistics.mean(latency), p50Ms=statistics.median(latency),
                       p95Ms=percentile_nearest_rank(latency, 95))
        for index, (path, digest) in enumerate(zip(outputs, expected), 1):
            item = by_index[index]
            rejection = case.get('expected_rejections', {}).get(str(index))
            if rejection:
                if item['status'] != 'failed' or item.get('responseStatus') or (
                        item.get('errorCode') != rejection['code'] or
                        item.get('boundary') != rejection['boundary'] or
                        rejection['message_contains'] not in item.get('error', '') or path.exists()):
                    raise ValueError(f'turn {index} differs from its expected native rejection')
                row['confirmedRejections'][str(index)] = item['error']
            elif item['status'] == 'executed':
                if not item['responseStatus'] or file_digest(path) != digest:
                    raise ValueError(f'turn {index} differs from its independent reference')
            elif path.exists():
                raise ValueError(f'turn {index} published output without successful execution')
        facility = state.get('facility', {})
        cleanup = state.get('cleanup', []) + facility.get('cleanup', [])
        if not cleanup or any(item['status'] != 'ZERO' or item.get('forced') for item in cleanup) or (
                facility.get('namespace_survivors') or facility.get('remaining_interfaces')):
            raise ValueError('native deployment cleanup is incomplete')
        rejected = bool(case.get('expected_rejections'))
        if (returncode != int(rejected) or state.get('status') != 'STOPPED' or
            state.get('needs_closeout') or state.get('execution') !=
                ('FAILED' if rejected else 'COMPLETE') or
            len(failed) != len(row['confirmedRejections']) or (not successes and not rejected)):
            raise ValueError(state.get('failure') or 'native deployment did not complete')
        if dropped and not case.get('allow_drops', False):
            raise ValueError('native workload dropped a request')
        if 'expected_providers_by_role' in case:
            assignments = read_role_assignments(evidence, providers, successes)
            row['assignmentsByRequest'] = assignments
            expected_assignment = case['expected_providers_by_role']
            for request_id, actual in assignments.items():
                if actual != expected_assignment:
                    raise ValueError(f'actual Provider role assignment differs for {request_id}')
        row['status'] = 'SUCCESS'
    except (OSError, KeyError, TypeError, ValueError) as exc:
        row['failureReason'] = str(exc)
    return row


def run_campaign(cases, out_root, timeout):
    out_root.mkdir(mode=0o700)
    rows = [run_case(*trial, log=out_root / f'run-{index:03d}.log', timeout=timeout)
            for index, trial in enumerate(cases, 1)]
    write_csv(out_root / 'llm-full-network-campaign-runs.csv', rows)
    summary = {'runs': len(rows), 'successfulRuns': sum(row['status'] == 'SUCCESS' for row in rows),
               'cases': rows}
    (out_root / 'llm-full-network-campaign-summary.json').write_text(
        json.dumps(summary, indent=2) + '\n', encoding='utf-8')
    return rows


def main(argv=None, *, marker='NDNSF_DI_LLM_FULL_NETWORK_CAMPAIGN_OK') -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--case-manifest', required=True, type=Path)
    parser.add_argument('--out-root', type=Path)
    parser.add_argument('--timeout', type=float, default=1800)
    parser.add_argument('--runtime-profile', default='')
    parser.add_argument('--runtime-resolved', default='')
    args = parser.parse_args(argv)
    if os.geteuid() != 0:
        parser.error('run the installed control interpreter with the MiniNDN uid')
    defaults = runtime_profile_defaults(args.runtime_profile, args.runtime_resolved)
    out_root = args.out_root or defaults.get('out_root')
    if out_root is None or not 0 < args.timeout < float('inf'):
        parser.error('a new output directory and positive finite timeout are required')
    cases = list(native_cases(args.case_manifest.resolve(strict=True)))
    out_root = Path(out_root).resolve()
    rows = run_campaign(cases, out_root, args.timeout)
    if any(row['status'] != 'SUCCESS' for row in rows):
        return 1
    print(marker, out_root)
    return 0


if __name__ == '__main__':
    sys.exit(main())
