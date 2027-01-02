"""Exercise the shipped ops wheel's read-only configuration path, not inference."""

import copy
import contextlib
import errno
import io
import hashlib
import importlib
import importlib.util
import json
import os
from pathlib import Path
import runpy
import shutil
import select
import signal
import socket
import struct
import subprocess
import sys
import time
from types import SimpleNamespace
import zipfile
import uuid
import venv

import pytest


ROOT = Path(__file__).resolve().parents[2]


@pytest.mark.parametrize('boundary', ['identity', 'missing', 'zombie', 'counters'])
@pytest.mark.parametrize('exited', [False, True])
def test_repo_benchmark_sampling_handles_exit_race_only_after_child_exit(
        ops, monkeypatch, tmp_path, boundary, exited):
    cluster = importlib.import_module('_spec217_ops.cluster')
    proof = dict(pid=12345, uid=os.getuid(), start_ticks=7, exe='/native/requester')
    waits = []

    def wait(timeout):
        waits.append(timeout)
        if not exited:
            raise subprocess.TimeoutExpired('/native/requester', timeout)
        return 0

    def identity(pid):
        if boundary == 'identity':
            raise FileNotFoundError('process exited while reading identity')
        if boundary == 'missing':
            return None
        if boundary == 'zombie':
            return dict(proof, exe='', state='Z')
        return proof

    class VanishedProc:
        def __truediv__(self, unused):
            return self

        def read_text(self):
            raise FileNotFoundError('process exited while reading counters')

    monkeypatch.setattr(cluster, 'process_identity', identity)
    monkeypatch.setattr(cluster, 'Path', lambda unused: VanishedProc())
    child = SimpleNamespace(poll=lambda: None, wait=wait)
    children = [(dict(kind='requester'), child, dict(proof=proof))]
    if exited:
        cluster._sample_repo_benchmark(tmp_path, children, 'periodic')
        sample = json.loads((tmp_path / 'repo-file-process-statistics.jsonl').read_text())
        assert sample['actors'] == {}
    else:
        error = cluster.ClusterError if boundary in ('missing', 'zombie') else FileNotFoundError
        with pytest.raises(error):
            cluster._sample_repo_benchmark(tmp_path, children, 'periodic')
    assert len(waits) == 1 and 0 < waits[0] <= 0.1


def test_repo_benchmark_sampling_keeps_identity_mismatch_failure(ops, monkeypatch, tmp_path):
    cluster = importlib.import_module('_spec217_ops.cluster')
    proof = dict(pid=12345, uid=os.getuid(), start_ticks=7, exe='/native/requester')
    monkeypatch.setattr(cluster, 'process_identity', lambda pid: dict(proof, start_ticks=8))
    children = [(dict(kind='requester'), SimpleNamespace(poll=lambda: None), dict(proof=proof))]
    with pytest.raises(cluster.ClusterError, match='identity changed'):
        cluster._sample_repo_benchmark(tmp_path, children, 'periodic')


@pytest.mark.parametrize('authentication', (None, 'manifest'))
def test_repo_file_benchmark_delegates_to_owned_cluster(ops, monkeypatch, authentication):
    _, cli = ops
    cluster = importlib.import_module('_spec217_ops.cluster')
    received = []
    def launch(*args, **kwargs):
        received.append((args, kwargs))
        return dict(status='STOPPED', execution='REPO_BENCHMARK_COMPLETE', failure=None,
                    cleanup=[dict(status='ZERO', forced=False)])
    monkeypatch.setattr(cluster, 'run_cluster', launch)
    arguments = ['cluster', 'benchmark-repo', '--config', '/deployment.json',
                 '--source', '/input.bin', '--expected-sha256', 'a' * 64, '--timing']
    expected = dict(source='/input.bin', sha256='a' * 64)
    if authentication:
        arguments += ['--authentication', authentication,
                      '--signing-certificate', '/test/KEY/data/issuer/v=1']
        expected['authentication'] = authentication
        expected['signing_certificate'] = '/test/KEY/data/issuer/v=1'
    with contextlib.redirect_stdout(io.StringIO()):
        status = cli.main(arguments)
    assert status == 0
    assert received[0][1]['repo_benchmark'] == expected
    assert received[0][1]['timing']


@pytest.mark.parametrize('extra', [False, True])
def test_repo_file_benchmark_rejects_small_input_before_launch(ops, minindn_deployment, extra):
    tmp_path, config = minindn_deployment
    cluster = importlib.import_module('_spec217_ops.cluster')
    if extra:
        config['repo_benchmark'] = dict(source_recipe='shake256-v1')
    source = tmp_path / 'small.bin'
    source.write_bytes(b'bad')
    with pytest.raises(cluster.ClusterError, match='500000000-byte'):
        cluster.run_cluster('benchmark-repo', write_config(tmp_path, config),
                            repo_benchmark=dict(source=str(source), sha256='a' * 64))


@pytest.mark.parametrize('phase', ['write', 'read'])
@pytest.mark.parametrize('tuned', [False, True])
@pytest.mark.parametrize('large', [False, True])
def test_repo_file_benchmark_forwards_independent_native_phase(ops, tmp_path, monkeypatch, phase,
                                                              tuned, large):
    _, cli = ops
    cluster = importlib.import_module('_spec217_ops.cluster')
    config = tmp_path / 'deployment.json'
    reference = tmp_path / 'reference.json'
    received = []

    def launch(*args, **kwargs):
        received.append(kwargs['repo_benchmark'])
        return dict(status='STOPPED', execution='REPO_BENCHMARK_COMPLETE', failure=None,
                    cleanup=[dict(status='ZERO', forced=False)])

    monkeypatch.setattr(cluster, '_locator', lambda path: (config, tmp_path / 'state'))
    monkeypatch.setattr(cluster, '_up', launch)
    arguments = ['cluster', 'benchmark-repo', '--config', str(config),
                 '--expected-sha256', 'a' * 64, '--phase', phase, '--reference', str(reference)]
    expected = dict(sha256='a' * 64, phase=phase, reference=str(reference))
    file_bytes = 20_000_000_000 if large else 500_000_000
    if large:
        arguments += ['--file-bytes', str(file_bytes)]
        expected['file_bytes'] = file_bytes
    if phase == 'write':
        source = tmp_path / 'input.bin'
        with source.open('wb') as output:
            output.truncate(file_bytes)
        arguments += ['--source', str(source)]
        expected['source'] = str(source)
    else:
        reference.write_text('{}')
    if tuned:
        arguments += ['--authentication', 'manifest']
        expected['authentication'] = 'manifest'
        tuning = {'manifest-segment-bytes': '7000' if phase == 'write' else '8400'}
        if phase == 'write':
            tuning.update({'manifest-group-segments': '3840', 'manifest-insert': 'compact',
                           'manifest-write-slots': '5'})
        else:
            tuning.update({'manifest-read-pipeline': 'quad', 'manifest-read-total-window': '64',
                           'manifest-owner-claims': 'targeted'})
        for flag, value in tuning.items():
            arguments += ['--' + flag, value]
        expected.update(tuning)
        cpu_file = tmp_path / 'placement.json'
        cpu_file.write_text('{"repo": [4, 5], "nfd.router": [12]}')
        arguments += ['--cpu-placement', str(cpu_file)]
        expected['cpu_placement'] = {'repo': [4, 5], 'nfd.router': [12]}
    with contextlib.redirect_stdout(io.StringIO()):
        assert cli.main(arguments) == 0
    assert received == [expected]


@pytest.mark.parametrize(('options', 'message'), [
    ({'phase': 'read'}, 'absolute reference'),
    ({'phase': 'read', 'source': '/input.bin'}, 'uses a reference file'),
    ({'phase': 'read', 'reference': '/missing/reference.json'}, 'existing reference'),
    ({'phase': 'read', 'authentication': 'digest'}, 'requires signed manifest authentication'),
    ({'phase': 'read', 'authentication': 'certificate'}, 'requires signed manifest authentication'),
    ({'phase': 'read', 'authentication': 'manifest', 'manifest-insert': 'compact'},
     'invalid manifest benchmark option'),
    ({'phase': 'read', 'authentication': 'manifest', 'manifest-read-total-window': '64'},
     'requires manifest-read-pipeline'),
])
def test_repo_file_benchmark_rejects_invalid_independent_read(ops, tmp_path, options, message):
    cluster = importlib.import_module('_spec217_ops.cluster')
    with pytest.raises(cluster.ClusterError, match=message):
        cluster.run_cluster('benchmark-repo', tmp_path / 'absent.json',
                            repo_benchmark=dict(sha256='a' * 64, **options))


@pytest.mark.parametrize('phase', ['write', 'write-read'])
def test_repo_benchmark_rejects_legacy_size_before_publication(ops, tmp_path, phase):
    cluster = importlib.import_module('_spec217_ops.cluster')
    options = {'phase': phase, 'sha256': 'a' * 64, 'manifest-segment-bytes': '8400'}
    with pytest.raises(cluster.ClusterError, match='invalid manifest benchmark option.*segment-bytes'):
        cluster.run_cluster('benchmark-repo', tmp_path / 'absent.json', repo_benchmark=options)


def test_repo_benchmark_placement_checks_available_cpu_and_owned_process(ops, monkeypatch):
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setattr(cluster.os, 'sched_getaffinity', lambda pid: {0, 4, 5, 12})
    config = {'actors': [{'id': 'repo', 'kind': 'repo', 'external': False},
                         {'id': 'external-repo', 'kind': 'repo', 'external': True}],
              'nodes': [{'id': 'router', 'nfd': {'mode': 'managed'}}]}
    assert cluster._benchmark_cpu_placement(config, {'repo': [5, 4], 'nfd.router': [12]}) == {
        'repo': [4, 5], 'nfd.router': [12]}
    for placement in ({'repo': [5, 5]}, {'repo': [999]}, {'repo': []}, {'repo': [True]},
                      {'unknown': [0]}, {'external-repo': [0]}):
        with pytest.raises(cluster.ClusterError, match='invalid benchmark CPU placement'):
            cluster._benchmark_cpu_placement(config, placement)


def test_cluster_isolated_provider_cores(ops, monkeypatch):
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setattr(cluster.os, 'sched_getaffinity', lambda pid: set(range(10)))
    monkeypatch.setattr(cluster, '_cpu_siblings', lambda cpu: {cpu, cpu ^ 1})
    providers = [{'id': name, 'kind': 'provider', 'external': False, 'resources': {'cpus': 4}}
                 for name in ('p0', 'p1')]
    config = {'actors': providers + [{'id': 'u', 'kind': 'requester', 'external': False}],
              'nodes': [{'id': 'r', 'nfd': {'mode': 'managed'}}]}
    mapping = {'p0': [0, 1, 2, 3], 'p1': [4, 5, 6, 7], 'u': [8], 'nfd.r': [8, 9]}

    def check(actors):
        return cluster._benchmark_cpu_placement(config, {'isolated_provider_cores': actors})

    assert check(mapping) == mapping
    affinity = set(range(10))
    monkeypatch.setattr(cluster.os, 'sched_getaffinity', lambda pid: affinity.copy())

    def set_affinity(pid, cpus):
        affinity.clear()
        affinity.update(cpus)

    monkeypatch.setattr(cluster.os, 'sched_setaffinity', set_affinity)
    with pytest.raises(RuntimeError, match='cancel'):
        with cluster._support_affinity(config, mapping):
            assert affinity == {8, 9}
            raise RuntimeError('cancel')
    assert affinity == set(range(10))
    with pytest.raises(cluster.ClusterError, match='full physical core'):
        check({**mapping, 'p0': [0, 1, 2, 4], 'p1': [3, 5, 6, 7]})
    for actor in ('u', 'nfd.r'):
        with pytest.raises(cluster.ClusterError, match='overlaps a Provider'):
            check({**mapping, actor: [7]})
        with pytest.raises(cluster.ClusterError, match='missing actors'):
            check({k: v for k, v in mapping.items() if k != actor})


def test_cluster_cpu_placement_requires_provider_budget_to_match_affinity(ops, monkeypatch):
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setattr(cluster.os, 'sched_getaffinity', lambda pid: set(range(6)))
    providers = [{'id': f'provider-{i}', 'kind': 'provider', 'external': False,
                  'resources': {'cpus': 3}} for i in range(2)]
    first = {'provider-0': [0, 1, 2]}
    both = {**first, 'provider-1': [3, 4, 5]}
    assert cluster._benchmark_cpu_placement({'actors': providers[:1], 'nodes': []}, first) == first
    config = {'actors': providers, 'nodes': [{'id': 'router', 'nfd': {'mode': 'managed'}}]}
    with_router = {**both, 'nfd.router': [2]}
    assert cluster._benchmark_cpu_placement(config, with_router) == with_router
    with pytest.raises(cluster.ClusterError, match='CPU placement is missing Providers: provider-1'):
        cluster._benchmark_cpu_placement(config, first)
    assert cluster._benchmark_cpu_placement({**config, 'operation': 'prepare'}, first) == first
    with pytest.raises(cluster.ClusterError, match='Provider provider-1 declares 3 CPUs'):
        cluster._benchmark_cpu_placement(config, {**first, 'provider-1': [3, 4]})
    with pytest.raises(cluster.ClusterError, match='Providers provider-0 and provider-1 share CPU 2'):
        cluster._benchmark_cpu_placement(config, {**first, 'provider-1': [2, 3, 4]})


def test_cluster_up_cli_passes_cpu_placement_and_warmup(ops, monkeypatch, tmp_path):
    cli = importlib.import_module('_spec217_ops.cli')
    cluster = importlib.import_module('_spec217_ops.cluster')
    received = []

    def run_cluster(action, path, timeout, **options):
        received.append((action, options))
        return {'status': 'COMPLETE'}

    monkeypatch.setattr(cluster, 'run_cluster', run_cluster)
    placement = tmp_path / 'placement.json'
    placement.write_text('{"provider-0": [1, 2], "nfd.router": [5]}')
    with contextlib.redirect_stdout(io.StringIO()):
        assert cli.main(['cluster', 'up', '--config', str(tmp_path / 'config.json'),
                         '--warmup-first-turn', '--cpu-placement', str(placement)]) == 0
    assert received == [('up', {'debug': False, 'timing': False, 'warmup_first_turn': True,
                               'cpu_placement': {'provider-0': [1, 2], 'nfd.router': [5]}})]
    with contextlib.redirect_stdout(io.StringIO()):
        assert cli.main(['cluster', 'up', '--config', str(tmp_path / 'config.json'),
                         '--performance-only']) == 0
    assert received[-1] == ('up', {'debug': False, 'timing': False, 'performance_only': True})


def test_minindn_warns_on_unreserved_space_and_enforces_actual_usage(ops, monkeypatch,
                                                                  tmp_path, capsys):
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setattr(cluster.shutil, 'which', lambda name: '/bin/' + name)
    monkeypatch.setattr(cluster.shutil, 'disk_usage', lambda _: SimpleNamespace(free=40))
    config = {'nodes': [], 'actors': [], 'platform': {'kind': 'minindn'},
              'storage': {'evidence_root': str(tmp_path), 'max_bytes': 100}}

    cluster._host_preflight(config)
    assert 'MiniNDN storage warning: 40 bytes free' in capsys.readouterr().err

    (tmp_path / 'log').write_bytes(b'x' * 101)
    with pytest.raises(cluster.ClusterError, match='STORAGE_BUDGET_EXCEEDED:101'):
        cluster._check_budget(config)


def test_budget_scan_during_assembly_cleanup(ops, tmp_path, monkeypatch):
    cluster = importlib.import_module('_spec217_ops.cluster')
    staging = tmp_path / '.staging' / 'assembly-1'
    staging.mkdir(parents=True)
    (tmp_path / 'resident').write_bytes(b'x' * 101)
    config = {'storage': {'cache_root': str(tmp_path), 'max_bytes': 100}}
    scan = os.scandir

    def racing_scan(path):
        if Path(path) == staging:
            staging.rmdir()
        return scan(path)

    with monkeypatch.context() as patch:
        patch.setattr(cluster.os, 'scandir', racing_scan)
        with pytest.raises(cluster.ClusterError, match='STORAGE_BUDGET_EXCEEDED:101'):
            cluster._check_budget(config)
    assert not staging.exists()
    config['storage']['max_bytes'] = 101
    assert cluster._check_budget(config) == 101

    def denied_scan(path):
        if Path(path) == staging.parent:
            raise PermissionError(str(path))
        return scan(path)

    with monkeypatch.context() as patch:
        patch.setattr(cluster.os, 'scandir', denied_scan)
        with pytest.raises(PermissionError):
            cluster._check_budget(config)


@pytest.mark.parametrize('cleanup', [[], [dict(status='ZERO', forced=True)],
    [dict(status='UNKNOWN', forced=False)], [dict(status='ZERO')]])
def test_repo_file_benchmark_rejects_unqualified_cleanup(ops, monkeypatch, cleanup):
    _, cli = ops
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setattr(cluster, 'run_cluster', lambda *args, **kwargs: dict(
        status='STOPPED', execution='REPO_BENCHMARK_COMPLETE', failure=None, cleanup=cleanup))
    with contextlib.redirect_stdout(io.StringIO()):
        assert cli.main(['cluster', 'benchmark-repo', '--config', '/deployment.json',
                         '--source', '/input.bin', '--expected-sha256', 'a' * 64]) == 1


@pytest.mark.parametrize('matches', [True, False])
def test_repo_file_benchmark_reads_installed_manifest_before_launch(ops, tmp_path,
                                                                  monkeypatch, matches):
    cluster = importlib.import_module('_spec217_ops.cluster')
    binary = tmp_path / 'bin/ndnsf-repo-file-benchmark'
    binary.parent.mkdir()
    binary.write_bytes(b'benchmark fixture')
    binary.chmod(0o700)
    manifest = tmp_path / 'installed.json'
    manifest.write_text(json.dumps(dict(files={str(binary): dict(installed=dict(
        kind='file', sha256=hashlib.sha256(binary.read_bytes()).hexdigest() if matches
        else 'a' * 64))})))
    config = dict(operation='prepare', platform=dict(kind='minindn'),
                  release=dict(prefix=str(tmp_path), manifest=str(manifest)))
    monkeypatch.setattr(cluster, 'load_deployment', lambda *args, **kwargs: config)
    def stop_before_mutation(unused):
        raise RuntimeError('manifest passed before mutation')
    monkeypatch.setattr(cluster, '_private_directory', stop_before_mutation)
    source = tmp_path / 'input.bin'
    with source.open('wb') as stream:
        stream.truncate(500_000_000)
    reason = 'manifest passed before mutation' if matches else 'installed release manifest'
    with pytest.raises(RuntimeError, match=reason):
        cluster._up(tmp_path / 'deployment.json', tmp_path / 'state', 30,
                    repo_benchmark=dict(source=str(source), sha256='a' * 64))
    assert not (tmp_path / 'state').exists()


@pytest.mark.parametrize('case', ['complete', 'missing-file', 'wrong-path', 'failed', 'unclean'])
def test_slurm_benchmark_cli_defers_only_frozen_recipe_and_requires_closeout(
        ops, monkeypatch, tmp_path, case):
    _, cli = ops
    slurm = importlib.import_module('_spec217_ops.slurm')
    source = str(tmp_path / 'job-local.bin')
    spec = dict(source=source, sha256='a' * 64, bytes=500_000_000, repetitions=1)
    if case != 'missing-file':
        spec['source_recipe'] = 'shake256-v1'
    manifest = tmp_path / 'manifest'
    manifest.write_text('{}')
    config = dict(schema='ndnsf-di-deployment-v1', deployment_id='benchmark',
                  platform=dict(kind='slurm-apptainer'), operation='repo-benchmark',
                  storage=dict(state_root=str(tmp_path / 'state'),
                               evidence_root=str(tmp_path / 'evidence')),
                  release=dict(manifest=str(manifest)), repo_benchmark=spec)
    path = write_config(tmp_path, config)
    monkeypatch.setattr(slurm.cluster, 'load_deployment', lambda path: config)
    submitted = []

    class Scheduler:
        def prepare_deployment(self, config, script, **kwargs):
            return dict(job_id='12345')

        def submit_deployment(self, config, reference, **kwargs):
            submitted.append(reference)
            return reference

        def deployment_status(self, reference, **kwargs):
            return dict(terminal=True, reference=reference)

    def snapshot(state, **kwargs):
        return dict(schema=slurm.SCHEMA, operation_stage=state['status'],
                    status='FAILED' if case == 'failed' else 'COMPLETE',
                    execution='REPO_BENCHMARK_COMPLETE', failure=None,
                    actor_cleanup='UNVERIFIED' if case == 'unclean' else 'ZERO')

    monkeypatch.setattr(slurm, 'SlurmApptainerAdapter', Scheduler)
    monkeypatch.setattr(slurm, 'snapshot', snapshot)
    args = ['cluster', 'benchmark-repo', '--config', str(path),
            '--source', source + ('.other' if case == 'wrong-path' else ''),
            '--expected-sha256', spec['sha256']]
    if case in ('missing-file', 'wrong-path'):
        with pytest.raises(SystemExit) as exc, contextlib.redirect_stderr(io.StringIO()) as err:
            cli.main(args)
        assert exc.value.code == 2 and not submitted
        assert ('500000000-byte' if case == 'missing-file' else
                'BENCHMARK_CLI_CONFIGURATION_MISMATCH') in err.getvalue()
    else:
        with contextlib.redirect_stdout(io.StringIO()):
            assert cli.main(args) == (0 if case == 'complete' else 1)
        assert len(submitted) == 1
        status = slurm.cluster._read_state(tmp_path / 'state' / 'benchmark')
        assert status['needs_closeout'] == (case != 'complete')
    assert not Path(source).exists()


def test_repo_file_benchmark_rejects_slurm_size_mismatch_before_launch(ops, tmp_path):
    slurm = importlib.import_module('_spec217_ops.slurm')
    source = dict(source='/input.bin', sha256='a' * 64)
    config = dict(operation='repo-benchmark', repo_benchmark=dict(source, bytes=500_000_000))
    with pytest.raises(slurm.cluster.ClusterError,
                       match='BENCHMARK_CLI_CONFIGURATION_MISMATCH:file_bytes'):
        slurm.up(config, None, tmp_path / 'state', 30,
                 repo_benchmark=dict(source, file_bytes=20_000_000_000))
    assert not (tmp_path / 'state').exists()


@pytest.mark.parametrize('timeout', [21600, 86400])
def test_slurm_up_preserves_long_finite_deadline(ops, tmp_path, monkeypatch, timeout):
    cluster = importlib.import_module('_spec217_ops.cluster')
    slurm = importlib.import_module('_spec217_ops.slurm')
    path = tmp_path / 'deployment.json'
    monkeypatch.setattr(cluster, '_locator', lambda _: (path, tmp_path / 'state'))
    monkeypatch.setattr(cluster, 'load_deployment', lambda _: {
        'platform': {'kind': 'slurm-apptainer'}})
    received = []
    monkeypatch.setattr(slurm, 'up', lambda *args: received.append(args[3]) or 'dispatched')
    assert cluster.run_cluster('up', path, timeout=timeout) == 'dispatched'
    assert received == [timeout]


def test_long_deadline_rejects_local_launch_before_side_effects(ops, tmp_path, monkeypatch):
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setattr(cluster, 'load_deployment', lambda _: {'platform': {'kind': 'host'}})
    root = tmp_path / 'must-not-create'
    with pytest.raises(cluster.ClusterError, match='requires MiniNDN or slurm-apptainer'):
        cluster._up(tmp_path / 'deployment.json', root, 21600)
    assert not root.exists()


@pytest.mark.parametrize('timeout,operation,admitted', [
    (3601, 'run', True), (86400, 'run', True),
    (86401, 'run', False), (3601, 'prepare', False),
])
def test_split_wan_host_long_deadline_reaches_only_inference_admission(
        ops, tmp_path, monkeypatch, timeout, operation, admitted):
    from contextlib import nullcontext
    cluster = importlib.import_module('_spec217_ops.cluster')
    path, root = tmp_path / 'deployment.json', tmp_path / 'state'
    config = {
        'operation': operation,
        'platform': {'kind': 'host'},
        'requester': {'wan_generation': {}},
        'actors': [
            {'kind': 'controller', 'external': True},
            {'kind': 'artifact-authority', 'external': True},
            {'kind': 'provider', 'external': True},
            {'kind': 'provider', 'external': False,
             'parameters': {'offer-backend': 'onnxruntime-cpu'},
             'resources': {'gpu_devices': []}},
        ],
    }
    monkeypatch.setattr(cluster, '_locator', lambda _: (path, root))
    monkeypatch.setattr(cluster, 'load_deployment', lambda *_a, **_kw: config)
    monkeypatch.setattr(cluster, '_read_state', lambda _: None)
    monkeypatch.setattr(cluster, '_private_directory', lambda _: None)
    monkeypatch.setattr(cluster, '_lock', lambda _: nullcontext())
    received = []

    def stop_before_launch(_config, budget):
        received.append(budget)
        raise RuntimeError('reached workstation trust admission before launch')

    monkeypatch.setattr(cluster, '_inspect_trust_resources', stop_before_launch)
    if admitted:
        with pytest.raises(RuntimeError, match='reached workstation trust admission'):
            cluster.run_cluster('up', path, timeout=timeout)
        assert received == [timeout]
    else:
        with pytest.raises(cluster.ClusterError, match='timeout above'):
            cluster.run_cluster('up', path, timeout=timeout)
        assert not received
    assert not root.exists()


@pytest.mark.parametrize('timeout', [21600, 86400, 259200])
def test_minindn_long_finite_deadline_reaches_admission(ops, tmp_path, monkeypatch, timeout):
    from contextlib import nullcontext
    cluster = importlib.import_module('_spec217_ops.cluster')
    path, root = tmp_path / 'deployment.json', tmp_path / 'state'
    monkeypatch.setattr(cluster, '_locator', lambda _: (path, root))
    monkeypatch.setattr(cluster, 'load_deployment', lambda _: {'platform': {'kind': 'minindn'}})
    monkeypatch.setattr(cluster, '_read_state', lambda _: None)
    monkeypatch.setattr(cluster, '_private_directory', lambda _: None)
    monkeypatch.setattr(cluster, '_lock', lambda _: nullcontext())
    received = []
    def stop_before_launch(config, budget):
        received.append(budget)
        raise RuntimeError('reached local trust admission before launch')
    monkeypatch.setattr(cluster, '_inspect_trust_resources', stop_before_launch)
    with pytest.raises(RuntimeError, match='reached local trust admission before launch'):
        cluster.run_cluster('up', path, timeout=timeout)
    assert received == [timeout]
    assert not root.exists()


@pytest.mark.parametrize('action,timeout', [('up', value) for value in
    (True, 0, -1, float('nan'), float('inf'), 259201)] +
    [('prepare', 86401), ('benchmark-repo', 86401), ('status', 3601), ('down', 3601)])
def test_cluster_deadline_rejects_invalid_before_configuration(ops, tmp_path, action, timeout):
    cluster = importlib.import_module('_spec217_ops.cluster')
    with pytest.raises(cluster.ClusterError, match='timeout must be'):
        cluster.run_cluster(action, tmp_path / 'absent.json', timeout=timeout)


@pytest.mark.parametrize('platform,operation', [
    ('slurm-apptainer', 'run'), ('host', 'run'), ('minindn', 'prepare')])
def test_multiday_deadline_rejects_other_operations_before_mutation(
        ops, tmp_path, monkeypatch, platform, operation):
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setattr(cluster, 'load_deployment', lambda _: {
        'platform': {'kind': platform}, 'operation': operation})
    root = tmp_path / 'must-not-create'
    with pytest.raises(cluster.ClusterError, match='requires a MiniNDN inference run'):
        cluster._up(tmp_path / 'deployment.json', root, 259200)
    assert not root.exists()


def test_allocation_long_deadline_reaches_bound_configuration_check(ops, monkeypatch, tmp_path):
    allocation = importlib.import_module('_spec217_ops.allocation')
    monkeypatch.setenv('SLURM_JOB_ID', '123')
    monkeypatch.setenv('SLURM_JOB_NODELIST', 'fixture-node')
    received = []
    monkeypatch.setattr(allocation, 'load_frozen', lambda *args: {})
    def run(args, config):
        received.append(args.timeout)
        return dict(status='STOPPED', execution='COMPLETE', failure=None)
    monkeypatch.setattr(allocation, 'run_allocation', run)
    argv = ['--deployment', str(tmp_path / 'configuration.json'), '--boot-id', 'boot',
            '--configuration-sha256', 'a' * 64, '--release-sha256', 'b' * 64,
            '--timeout', '21600']
    assert allocation.main(argv) == 0
    assert received == [21600]
    with pytest.raises(SystemExit) as error:
        allocation.main(argv[:-1] + ['86401'])
    assert error.value.code == 2
    assert received == [21600]


def test_provider_close_honors_native_drain_budget_above_old_process_cap(ops, tmp_path):
    cluster = importlib.import_module('_spec217_ops.cluster')
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID='source', NDNSF_DEPLOYMENT_BOOT_ID='drain-boot',
                    NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
    script = ('import signal,sys,time; signal.signal(signal.SIGTERM,lambda *args:sys.exit(0)); '
              'print("ready",flush=True); time.sleep(30)')
    child = subprocess.Popen([sys.executable, '-c', script], env=dict(os.environ, **bindings),
                             start_new_session=True, stdout=subprocess.PIPE, text=True)
    try:
        assert child.stdout.readline().strip() == 'ready'
        proof = cluster.process_identity(child.pid)
        log = tmp_path / 'ready.log'
        log.write_text(json.dumps(dict(event='NDNSF_DEPLOYMENT_READY', actor_id='source',
            boot_id='drain-boot', config_sha256='a' * 64, identity='/source',
            native_boot_id='native-boot', pid=child.pid, stop_grace_ms=135000)) + '\n')
        row = dict(id='source', kind='provider', proof=proof, log=str(log))
        assert cluster._ready(row, dict(id='source', kind='provider', identity='/source'),
                              dict(boot_id='drain-boot', configuration_sha256='a' * 64))
        assert row['stop_grace_ms'] == 135000
        result = cluster._stop_launch(row)
        assert result['status'] == 'ZERO' and result['exitCode'] == 0
        assert not result['forced']
    finally:
        if child.poll() is None:
            os.killpg(child.pid, signal.SIGKILL)
            child.wait(timeout=5)
        child.stdout.close()


def test_repo_close_leaves_time_for_native_owner_drain(ops):
    cluster = importlib.import_module('_spec217_ops.cluster')
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID='repo', NDNSF_DEPLOYMENT_BOOT_ID='drain-boot',
                    NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
    script = """
import signal
import sys
import time

def drain(signum, frame):
    time.sleep(5.5)
    sys.exit(0)

signal.signal(signal.SIGTERM, drain)
print("ready", flush=True)
time.sleep(30)
"""
    child = subprocess.Popen([sys.executable, '-c', script], env=dict(os.environ, **bindings),
                             start_new_session=True, stdout=subprocess.PIPE, text=True)
    try:
        assert child.stdout.readline().strip() == 'ready'
        row = dict(kind='repo', proof=cluster.process_identity(child.pid))
        result = cluster._stop_launch(row)
        assert result['status'] == 'ZERO' and result['exitCode'] == 0, result
        assert not result['forced']
    finally:
        if child.poll() is None:
            os.killpg(child.pid, signal.SIGKILL)
            child.wait(timeout=5)
        child.stdout.close()


@pytest.mark.parametrize('grace', [0, -1, True, 615001, '135000'])
def test_provider_ready_rejects_invalid_native_stop_budget(ops, tmp_path, grace):
    cluster = importlib.import_module('_spec217_ops.cluster')
    log = tmp_path / 'ready.log'
    log.write_text(json.dumps(dict(event='NDNSF_DEPLOYMENT_READY', actor_id='source',
        boot_id='drain-boot', config_sha256='a' * 64, identity='/source',
        native_boot_id='native-boot', pid=123, stop_grace_ms=grace)) + '\n')
    row = dict(id='source', kind='provider', proof=dict(pid=123), log=str(log))
    assert not cluster._ready(row, dict(id='source', kind='provider', identity='/source'),
                              dict(boot_id='drain-boot', configuration_sha256='a' * 64))
    assert 'stop_grace_ms' not in row


@pytest.mark.parametrize('timeout,completes', [(150, True), (50, False)])
def test_operator_stop_observation_honors_declared_grace_and_caller_timeout(
        ops, tmp_path, monkeypatch, timeout, completes):
    cluster = importlib.import_module('_spec217_ops.cluster')
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID='source', NDNSF_DEPLOYMENT_BOOT_ID='drain-boot',
                    NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
    row = dict(id='source', kind='provider', bindings=bindings, stop_grace_ms=135000,
               expected_exe='/usr/bin/python3',
               proof=dict(pid=123, exe='/usr/bin/python3', bindings=bindings))
    state = dict(status='REQUEST_RUNNING', boot_id='drain-boot', configuration_sha256='a' * 64,
                 evidence_root=str(tmp_path), launches=[row])
    cluster.write_json(tmp_path / 'configuration.json', dict(
        actors=[dict(id='source', kind='provider', external=False)]))
    clock = [0.0]
    monkeypatch.setattr(cluster.time, 'monotonic', lambda: clock[0])
    monkeypatch.setattr(cluster.time, 'sleep', lambda unused: clock.__setitem__(0, clock[0] + 31))
    monkeypatch.setattr(cluster, '_operation_active', lambda *unused: True)
    monkeypatch.setattr(cluster, 'owned_state', lambda proof: 'EXITED' if clock[0] >= 90 else 'RUNNING')
    def observe(unused):
        current = copy.deepcopy(state)
        if clock[0] >= 90:
            current['launches'][0]['operator_stop'] = dict(
                request=cluster._provider_stop_request(row),
                result=dict(status='ZERO', forced=False, exitCode=0))
        return current
    monkeypatch.setattr(cluster, '_read_state', observe)
    if completes:
        assert cluster._stop_provider(tmp_path, state, 'source', timeout)['status'] == 'ACTOR_STOPPED'
        assert clock[0] == 93
    else:
        with pytest.raises(cluster.ClusterError, match='acknowledgement timed out'):
            cluster._stop_provider(tmp_path, state, 'source', timeout)


@pytest.mark.parametrize('failed_by_signal,matching_pid', [(False, True), (True, True), (False, False)])
def test_close_keeps_actual_reaped_requester_exit(ops, tmp_path, failed_by_signal, matching_pid):
    cluster = importlib.import_module('_spec217_ops.cluster')
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID='requester', NDNSF_DEPLOYMENT_BOOT_ID='cleanup-boot',
                    NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
    script = "import sys; print('ready', flush=True); sys.stdin.readline(); sys.exit(1)"
    with subprocess.Popen([sys.executable, '-c', script], env=dict(os.environ, **bindings),
                          start_new_session=True, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as child:
        try:
            assert child.stdout.readline().strip() == 'ready'
            proof = cluster.process_identity(child.pid)
            if failed_by_signal:
                child.terminate()
            else:
                child.stdin.write('\n')
                child.stdin.flush()
            code = child.wait(timeout=5)
        finally:
            if child.poll() is None:
                child.kill()
                child.wait(timeout=5)
    assert code == (-signal.SIGTERM if failed_by_signal else 1)
    row = dict(id='requester', kind='requester', bindings=bindings, proof=proof, expected_exe=proof['exe'])
    state = dict(schema='ndnsf-di-host-operation-v1', deployment_id='cleanup-fixture',
                 status='REQUEST_RUNNING', boot_id='cleanup-boot', configuration_sha256='a' * 64,
                 evidence_root=str(tmp_path), launches=[row],
                 requester=dict(pid=child.pid if matching_pid else child.pid + 1,
                                exit_code=code, completion='EXITED'))
    cluster._close(state, tmp_path)
    assert state['cleanup'][0].get('exitCode') == (code if matching_pid else None)


def test_close_keeps_repo_and_transport_alive_until_providers_exit(ops, tmp_path):
    cluster = importlib.import_module('_spec217_ops.cluster')
    children = {}
    rows = {}
    script = '''import os, signal, sys, time
def close(*unused):
    try:
        for value in sys.argv[1:]:
            os.kill(int(value), 0)
    except ProcessLookupError:
        sys.exit(7)
    sys.exit(0)
signal.signal(signal.SIGTERM, close)
print('ready', flush=True)
time.sleep(30)
'''
    try:
        for actor_id, kind in [('nfd.a', 'nfd'), ('repo', 'repo'),
                               ('source', 'provider'), ('backup', 'provider'),
                               ('requester', 'requester')]:
            bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID=actor_id,
                            NDNSF_DEPLOYMENT_BOOT_ID='cleanup-boot',
                            NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
            dependencies = [str(children[key].pid) for key in ('repo', 'nfd.a')] \
                if kind == 'provider' else []
            child = subprocess.Popen([sys.executable, '-c', script, *dependencies],
                                     env=dict(os.environ, **bindings), start_new_session=True,
                                     stdout=subprocess.PIPE, text=True)
            children[actor_id] = child
            assert child.stdout.readline().strip() == 'ready'
            proof = cluster.process_identity(child.pid)
            rows[actor_id] = dict(id=actor_id, kind=kind, bindings=bindings, proof=proof,
                                  expected_exe=proof['exe'])
        state = dict(schema='ndnsf-di-host-operation-v1', deployment_id='cleanup-fixture',
                     status='REQUEST_RUNNING', boot_id='cleanup-boot',
                     configuration_sha256='a' * 64, evidence_root=str(tmp_path),
                     launches=[rows[key] for key in
                               ('nfd.a', 'source', 'repo', 'backup', 'requester')])
        result = cluster._close(state, tmp_path)
        assert result['status'] == 'STOPPED'
        assert all(row.get('exitCode') == 0 and not row['forced']
                   for row in state['cleanup'])
    finally:
        for child in children.values():
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGKILL)
                child.wait(timeout=5)
            child.stdout.close()


def test_operator_stop_uses_actual_owned_process_receipt(ops, tmp_path, monkeypatch):
    cluster = importlib.import_module('_spec217_ops.cluster')
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID='source', NDNSF_DEPLOYMENT_BOOT_ID='boot-123',
                    NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
    script = ('import signal,sys,time; '
              'signal.signal(signal.SIGTERM,lambda *args:sys.exit(0)); '
              'print("ready",flush=True); time.sleep(30)')
    child = subprocess.Popen([sys.executable, '-c', script], env=dict(os.environ, **bindings),
                             start_new_session=True, stdout=subprocess.PIPE, text=True)
    try:
        assert child.stdout.readline().strip() == 'ready'
        proof = cluster.process_identity(child.pid)
        assert proof and proof['bindings'] == bindings
        row = dict(id='source', kind='provider', bindings=bindings, proof=proof,
                   expected_exe=proof['exe'])
        actor = dict(id='source', kind='provider', identity='/source', external=False)
        state = dict(schema='ndnsf-di-host-operation-v1', deployment_id=tmp_path.name,
                     status='REQUEST_RUNNING', boot_id='boot-123',
                     configuration_sha256='a' * 64, launches=[row], evidence_root=str(tmp_path))
        cluster.write_json(tmp_path / 'configuration.json', dict(actors=[actor]))
        cluster.write_json(tmp_path / 'state.json', state)
        persist = cluster.write_json
        read_state = cluster._read_state
        owner_state = copy.deepcopy(state)
        owner_row = owner_state['launches'][0]
        commands = []
        reads = []
        def read_ack(root):
            reads.append(root)
            return read_state(root)
        def owner_guard_after_publication(path, value):
            persist(path, value)
            if path.name.startswith('stop-provider-'):
                commands.append(value)
                cluster._consume_provider_stops(tmp_path, owner_state, [(actor, child, owner_row)])
        monkeypatch.setattr(cluster, 'write_json', owner_guard_after_publication)
        monkeypatch.setattr(cluster, '_read_state', read_ack)
        monkeypatch.setattr(cluster, '_operation_active', lambda root, state: True)
        first = cluster._stop_provider(tmp_path, state, 'source', 1)
        assert first['status'] == 'ACTOR_STOPPED'
        assert len(commands) == 1
        assert reads
        assert 'operator_stop' not in row
        state, row = owner_state, owner_row
        assert row['operator_stop']['result']['exitCode'] == 0
        assert cluster._operator_stop_complete(row)
        cluster._check_running([(actor, child, row)])
        assert 'withdrawal' not in row
        monkeypatch.setattr(cluster, 'stop_owned', lambda proof: pytest.fail('duplicate stop'))
        cluster._consume_provider_stops(tmp_path, state, [(actor, child, row)])
        result = cluster._stop_provider(tmp_path, state, 'source', 1)
        assert result['status'] == 'ACTOR_STOPPED'
        assert result['kv_safety'] == 'NOT_EVALUATED'
        assert len(commands) == 1
    finally:
        if child.poll() is None:
            os.killpg(child.pid, signal.SIGKILL)
            child.wait(timeout=5)
        child.stdout.close()


@pytest.mark.parametrize('failure', ['boot', 'proof', 'already-exited', 'forced', 'nonzero'])
def test_operator_stop_rejects_invalid_or_unsuccessful_stops(ops, tmp_path, monkeypatch, failure):
    cluster = importlib.import_module('_spec217_ops.cluster')
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID='source', NDNSF_DEPLOYMENT_BOOT_ID='boot-123',
                    NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
    row = dict(id='source', kind='provider', bindings=bindings,
               proof=dict(pid=123, exe='/usr/bin/python3', bindings=bindings),
               expected_exe='/usr/bin/python3', log=str(tmp_path / 'unused.log'))
    actor = dict(id='source', kind='provider', identity='/source')
    state = dict(status='REQUEST_RUNNING', boot_id='boot-123',
                 configuration_sha256='a' * 64, launches=[row])
    request = copy.deepcopy(cluster._provider_stop_request(row))
    if failure == 'boot':
        request['bindings']['NDNSF_DEPLOYMENT_BOOT_ID'] = 'stale'
    if failure == 'proof':
        request['proof']['pid'] = 456
    cluster.write_json(cluster._provider_stop_path(tmp_path, state, 'source'), request)
    child = SimpleNamespace(returncode=0 if failure == 'already-exited' else None)
    child.poll = lambda: child.returncode
    monkeypatch.setattr(cluster, 'owned_state', lambda proof: 'RUNNING')
    calls = []
    def stop(proof):
        calls.append(proof)
        # Popen may report zero after stop_owned's waitpid; the receipt still governs.
        child.returncode = 0
        return dict(status='ZERO', forced=failure == 'forced', exitCode=4 if failure == 'nonzero' else 0)
    monkeypatch.setattr(cluster, 'stop_owned', stop)
    with pytest.raises(cluster.ClusterError):
        cluster._consume_provider_stops(tmp_path, state, [(actor, child, row)])
    assert bool(calls) == (failure in ('forced', 'nonzero'))
    assert not cluster._operator_stop_complete(row)
    if failure in ('boot', 'proof'):
        cluster._check_running([(actor, child, row)])
    else:
        with pytest.raises(cluster.ClusterError, match='CHILD_EXIT'):
            cluster._check_running([(actor, child, row)])


@pytest.mark.parametrize('kind,external', [('requester', False), ('repo', False), ('provider', True)])
def test_operator_stop_rejects_nonmanaged_provider(ops, tmp_path, kind, external):
    cluster = importlib.import_module('_spec217_ops.cluster')
    cluster.write_json(tmp_path / 'configuration.json', {
        'actors': [dict(id='actor', kind=kind, external=external)]})
    state = dict(evidence_root=str(tmp_path), launches=[])
    with pytest.raises(cluster.ClusterError, match='managed local Provider'):
        cluster._stop_provider(tmp_path, state, 'actor', 1)
    assert not (tmp_path / 'cancel.json').exists()


def test_operator_stop_cli_preserves_default_down_and_rejects_remote(ops, tmp_path, monkeypatch):
    cluster = importlib.import_module('_spec217_ops.cluster')
    cli = importlib.import_module('_spec217_ops.cli')
    original = cluster.run_cluster
    calls = []
    def run(action, path, timeout, **options):
        calls.append((action, options))
        return {'status': 'ACTOR_STOPPED' if options.get('actor_id') else 'STOPPED'}
    monkeypatch.setattr(cluster, 'run_cluster', run)
    assert cli.main(['cluster', 'down', '--config', 'fixture', '--actor', 'source']) == 0
    assert calls[-1][1]['actor_id'] == 'source'
    assert cli.main(['cluster', 'down', '--config', 'fixture']) == 0
    assert 'actor_id' not in calls[-1][1]
    monkeypatch.setattr(cluster, '_locator', lambda path: (Path('fixture'), tmp_path))
    monkeypatch.setattr(cluster, '_private_directory', lambda root: None)
    monkeypatch.setattr(cluster, '_read_state', lambda root: {'schema': 'ndnsf-di-slurm-operation-v1'})
    with pytest.raises(cluster.ClusterError, match='local deployment owner'):
        original('down', 'fixture', actor_id='source')
    assert not (tmp_path / 'cancel.json').exists()


@pytest.mark.parametrize('change', ['none', 'missing', 'missing-log', 'boot', 'config', 'pid', 'identity',
                                  'native-boot', 'operation', 'nonzero', 'actor-kind',
                                  'large-log', 'large-log-wrong-boot', 'partial-event',
                                  'boundary-event'])
def test_source_exit_requires_exact_native_withdrawal_binding(ops, tmp_path, change):
    cluster = importlib.import_module('_spec217_ops.cluster')
    actor = dict(id='source', kind='provider', identity='/source')
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID='source', NDNSF_DEPLOYMENT_BOOT_ID='boot-123',
                    NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
    row = dict(id='source', kind='provider', bindings=bindings, proof=dict(pid=123),
               native_boot_id='native-123', native_identity='/source', log=str(tmp_path / 'source.log'))
    event = dict(event='NDNSF_DEPLOYMENT_WITHDRAWN', actor_id='source', boot_id='boot-123',
                 config_sha256='a' * 64, pid=123, identity='/source', native_boot_id='native-123',
                 withdrawal_id='withdraw-123')
    field = {'boot': 'boot_id', 'config': 'config_sha256', 'pid': 'pid', 'identity': 'identity',
             'native-boot': 'native_boot_id', 'operation': 'withdrawal_id'}.get(change)
    if field:
        event[field] = 124 if field == 'pid' else '/wrong' if field == 'identity' else ''
    if change == 'large-log-wrong-boot':
        event['boot_id'] = 'wrong'
    if change == 'actor-kind':
        actor['kind'] = row['kind'] = 'repo'
    wire = json.dumps(event) + '\n'
    if change in ('large-log', 'large-log-wrong-boot'):
        wire = 'x' * (2 * 1024 * 1024) + '\n' + wire
    elif change == 'partial-event':
        wire = 'x' * (2 * 1024 * 1024) + wire + 'x' * (1024 * 1024 - len(wire))
    elif change == 'boundary-event':
        wire = 'x' * (2 * 1024 * 1024 - 1) + '\n' + wire + 'x' * (1024 * 1024 - len(wire))
    Path(row['log']).write_text('' if change == 'missing' else wire)
    if change == 'missing-log':
        Path(row['log']).unlink()
    code = 2 if change == 'nonzero' else 0
    child = SimpleNamespace(returncode=code, poll=lambda: code)
    if change in ('none', 'large-log', 'boundary-event'):
        cluster._check_running([(actor, child, row)])
        assert row['withdrawal'] == event
    else:
        with pytest.raises(cluster.ClusterError, match='CHILD_EXIT:source:'):
            cluster._check_running([(actor, child, row)])


@pytest.mark.parametrize('change', ['none', 'launch', 'allocation', 'symlink', 'active',
                                  'nonterminal', 'foreign-boot', 'foreign-config', 'integer-proof'])
def test_cancel_before_allocation_requires_bound_scheduler_proof(ops, tmp_path, monkeypatch, change):
    backend = importlib.import_module('_spec217_ops.slurm')
    root, evidence = tmp_path / 'pending', tmp_path / 'evidence'
    backend.cluster._private_directory(root)
    backend.cluster._private_directory(evidence)
    reference = dict(boot_id='a' * 32, configuration_sha256='b' * 64, job_id='42')
    state = dict(schema=backend.SCHEMA, deployment_id='pending', boot_id='a' * 32,
                 configuration_sha256='b' * 64, evidence_root=str(evidence),
                 status='AWAITING_NODE_AUDIT', job_reference=reference, failure=None,
                 needs_closeout=False, launches=[])
    scheduler = dict(reference=reference, terminal=True, state='CANCELLED', status='TERMINAL',
                     live_verified=False, never_allocated=True)
    if change == 'launch':
        state['launches'] = [dict(id='unexpected')]
    elif change == 'allocation':
        backend.cluster.write_json(evidence / 'allocation.json', {})
    elif change == 'symlink':
        (evidence / 'allocation.json').symlink_to(evidence / 'absent')
    elif change == 'active':
        scheduler.update(state='RUNNING', live_verified=True)
    elif change == 'nonterminal':
        scheduler['terminal'] = False
    elif change == 'foreign-boot':
        reference['boot_id'] = 'c' * 32
    elif change == 'foreign-config':
        reference['configuration_sha256'] = 'c' * 64
    elif change == 'integer-proof':
        scheduler['never_allocated'] = 1

    class Adapter:
        def deployment_status(self, value, **kwargs):
            assert value == reference
            return copy.deepcopy(scheduler)

        cancel_deployment = deployment_status

    monkeypatch.setattr(backend, 'SlurmApptainerAdapter', Adapter)
    backend.cluster.write_json(root / 'state.json', state)
    result = backend.snapshot(state, timeout=2)
    closed = backend.run_slurm('down', tmp_path / 'unused.json', root, timeout=2)
    persisted = json.loads((root / 'state.json').read_text())
    if change == 'none':
        assert result['status'] == 'STOPPED' and result['actor_cleanup'] == 'ZERO'
        assert result['cleanup_scope'] == 'SCHEDULER_NEVER_ALLOCATED'
        assert result['execution'] == 'NOT_STARTED' and result['oracle'] == 'NOT_RUN'
        assert result['failure'] == 'DEPLOYMENT_CANCELLED_BEFORE_ALLOCATION'
        assert closed['operation_stage'] == persisted['status'] == 'STOPPED'
        assert persisted['needs_closeout'] is False
    else:
        assert result['status'] == closed['status'] == 'UNKNOWN'
        assert result['actor_cleanup'] == 'UNVERIFIED' and persisted['needs_closeout'] is True


def _install_test_name_codec(site):
    import aenum
    import ndn.encoding

    shutil.copytree(Path(ndn.encoding.__file__).parents[1], site / 'ndn',
                    ignore=shutil.ignore_patterns('__pycache__', '*.pyc'))
    shutil.copytree(Path(aenum.__file__).parent, site / 'aenum',
                    ignore=shutil.ignore_patterns('__pycache__', '*.pyc'))


@pytest.fixture(scope="module")
def ops(tmp_path_factory):
    root = tmp_path_factory.mktemp("deployment-wheel")
    source = root / "source/NDNSF-DistributedInference"
    profiles = source / "packaging/python/ops"
    shutil.copytree(ROOT / "NDNSF-DistributedInference/packaging/python/ops", profiles,
                    ignore=shutil.ignore_patterns("build", "dist", "*.egg-info", "__pycache__"))
    package = source / "ndnsf_distributed_inference"
    package.mkdir(exist_ok=True)
    shutil.copyfile(ROOT / "NDNSF-DistributedInference/ndnsf_di_launcher.py",
                    source / "ndnsf_di_launcher.py")
    # find_packages traverses this build-time marker; the Ops wheel deliberately
    # excludes it and must work as its own namespace portion after installation.
    shutil.copyfile(ROOT / "NDNSF-DistributedInference/ndnsf_distributed_inference/__init__.py",
                    package / "__init__.py")
    shutil.copytree(ROOT / "NDNSF-DistributedInference/ndnsf_distributed_inference/ops", package / "ops",
                    ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
    helper = root / "source/packaging/ndnsf-di-container/lib/allocation_topology.py"
    helper.parent.mkdir(parents=True)
    shutil.copyfile(ROOT / "packaging/ndnsf-di-container/lib/allocation_topology.py", helper)
    processes = root / "source/Experiments/TigerCluster/runtime/processes.py"
    processes.parent.mkdir(parents=True)
    shutil.copyfile(ROOT / "Experiments/TigerCluster/runtime/processes.py", processes)
    for name in ('__init__.py', 'base.py', 'slurm_apptainer.py'):
        relative = Path('packaging/ndnsf-di-container/lib/adapters') / name
        target = root / 'source' / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / relative, target)
    for name in ('run-allocation-topology.sh', 'configure-allocation-routes.sh',
                 'run-container.sh', 'stage-sif.sh', 'validate-local-sif-build-record.py'):
        relative = Path('Experiments/TigerCluster/adapters/slurm-apptainer/scripts') / name
        target = root / 'source' / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / relative, target)
    wheels = root / "wheels"
    built = subprocess.run([sys.executable, "-m", "pip", "wheel", "--no-deps", "--no-index",
                    "--no-build-isolation", str(profiles),
                    "-w", str(wheels)],
                   capture_output=True, text=True, timeout=120)
    assert built.returncode == 0, built.stderr[-4000:]
    assert len(list(wheels.glob("*.whl"))) == 1
    environment = root / 'environment'
    base_python = Path(sys._base_executable).resolve(strict=True)
    subprocess.run([str(base_python), '-I', '-m', 'venv', '--without-pip',
                    '--symlinks', str(environment)],
                   check=True, capture_output=True, text=True, timeout=30)
    subprocess.run([str(environment / 'bin/python3'), '-I', '-c',
                    'import encodings,sys; assert sys.prefix == sys.argv[1]', str(environment)],
                   check=True, capture_output=True, text=True, timeout=10)
    installed_root = environment / 'lib' / ('python%d.%d' % sys.version_info[:2]) / 'site-packages'
    for wheel in wheels.glob("*.whl"):
        with zipfile.ZipFile(wheel) as archive:
            archive.extractall(installed_root)
    # Install the existing declared pure Python Name codec into this isolated
    # fixture environment; native DI/runtime packages are not copied.
    _install_test_name_codec(installed_root)
    installed = installed_root / 'ndnsf_distributed_inference/ops'
    # A private package name isolates these configuration tests from any host
    # DI owner. Both parser and helper bytes come from the actual built wheel.
    spec = importlib.util.spec_from_file_location(
        "_spec217_ops", installed / "__init__.py", submodule_search_locations=[str(installed)])
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    parser = importlib.import_module("_spec217_ops.deployment_config")
    cli = importlib.import_module("_spec217_ops.cli")
    assert Path(parser.__file__).parent == installed
    yield parser, cli
    for name in list(sys.modules):
        if name == "_spec217_ops" or name.startswith("_spec217_ops."):
            del sys.modules[name]


def test_ops_wheel_console_entry_runs_outside_source_checkout(ops, tmp_path):
    parser, _ = ops
    installed = Path(parser.__file__)
    fixture_environment = next(parent for parent in installed.parents
                               if (parent/'pyvenv.cfg').is_file())
    wheels = sorted((fixture_environment.parent/'wheels').glob('*.whl'))
    wheel = next(path for path in wheels if path.name.startswith('ndnsf_di_ops-'))
    with zipfile.ZipFile(wheel) as archive:
        assert archive.read('ndnsf_di_launcher.py') == (
            ROOT/'NDNSF-DistributedInference/ndnsf_di_launcher.py').read_bytes()
        validator = Path('adapters/slurm-apptainer/scripts/validate-local-sif-build-record.py')
        embedded_validator = Path('ndnsf_distributed_inference/ops/_container') / validator
        source_validator = (ROOT / 'Experiments/TigerCluster' / validator).read_bytes()
        assert (ROOT / 'NDNSF-DistributedInference' / embedded_validator).read_bytes() == source_validator
        assert archive.read(embedded_validator.as_posix()) == source_validator
    environment = tmp_path/'control'
    venv.EnvBuilder(with_pip=False).create(environment)
    python = str(environment/'bin/python')
    subprocess.run([sys.executable, '-m', 'pip', '--python', python, 'install',
                    '--no-deps', '--no-index', '--force-reinstall',
                    *map(str, wheels)], check=True, capture_output=True, text=True, timeout=60)
    _install_test_name_codec(
        environment / 'lib' / ('python%d.%d' % sys.version_info[:2]) / 'site-packages')
    unrelated = tmp_path/'unrelated'
    unrelated.mkdir()
    result = subprocess.run([str(environment/'bin/ndnsf-di'), '--help'], cwd=unrelated,
                            capture_output=True, text=True, timeout=15)
    assert result.returncode == 0, result.stderr
    assert 'cluster' in result.stdout


def test_ops_only_namespace_cannot_borrow_a_regular_parent_from_system_site(ops, tmp_path):
    parser, _ = ops
    installed = Path(parser.__file__)
    source_environment = next(parent for parent in installed.parents
                              if (parent / 'pyvenv.cfg').is_file())
    wheel = next((source_environment.parent / 'wheels').glob('ndnsf_di_ops-*.whl'))
    environment = tmp_path / 'ops-only'
    venv.EnvBuilder(with_pip=False, system_site_packages=True).create(environment)
    site = environment / 'lib' / ('python%d.%d' % sys.version_info[:2]) / 'site-packages'
    with zipfile.ZipFile(wheel) as archive:
        archive.extractall(site)
    assert not (site / 'ndnsf_distributed_inference/__init__.py').exists()
    foreign = tmp_path / 'foreign-system-site'
    parent = foreign / 'ndnsf_distributed_inference'
    parent.mkdir(parents=True)
    (parent / '__init__.py').write_text('raise RuntimeError("FOREIGN_DI_OWNER_IMPORTED")\n')
    code = '''
import sys
from pathlib import Path
site, foreign = map(Path, sys.argv[1:])
sys.path.append(str(foreign))
import ndnsf_di_launcher as launcher
assert Path(launcher.__file__).resolve().parent == site.resolve()
sys.argv = ['ndnsf-di', '--help']
try:
    launcher.main()
except SystemExit as result:
    assert result.code == 0
import ndnsf_distributed_inference.ops as ops
assert Path(ops.__file__).resolve().parent == site.resolve() / 'ndnsf_distributed_inference/ops'
'''
    result = subprocess.run([str(environment / 'bin/python'), '-I', '-c', code,
                             str(site), str(foreign)], capture_output=True, text=True, timeout=15)
    assert result.returncode == 0, result.stderr


def test_shipped_ops_console_entrypoint_resolves_in_isolated_install(ops, tmp_path):
    parser, _ = ops
    site = Path(parser.__file__).parents[2]
    python = site.parents[2] / 'bin/python3'
    poison = tmp_path / 'poison'
    poison.mkdir()
    (poison / 'ndnsf_di_launcher.py').write_text('raise RuntimeError("CHECKOUT_IMPORTED")\n')
    code = ('import importlib.metadata as m,sys; from pathlib import Path; '
            'dist=m.distribution("ndnsf-di-ops"); site=Path(sys.argv[1]).resolve(); '
            'assert Path(dist.locate_file("")).resolve()==site; '
            'entry=next(e for e in dist.entry_points '
            'if e.group=="console_scripts" and e.name=="ndnsf-di"); '
            'assert entry.value=="ndnsf_di_launcher:main"; '
            'import ndnsf_di_launcher as boot; '
            'assert Path(boot.__file__).resolve()==site/"ndnsf_di_launcher.py"; '
            'assert entry.load() is boot.main; '
            'sys.argv=["ndnsf-di","--help"]; raise SystemExit(entry.load()())')
    result = subprocess.run([str(python), '-I', '-c', code, str(site)],
                            env=dict(os.environ, PYTHONPATH=str(poison)),
                            capture_output=True, text=True, timeout=15)
    assert result.returncode == 0, result.stderr
    assert 'cluster' in result.stdout


def test_ops_packer_rejects_missing_declared_console_launcher(tmp_path):
    source = tmp_path/'source/NDNSF-DistributedInference'
    profile = source/'packaging/python/ops'
    shutil.copytree(ROOT/'NDNSF-DistributedInference/packaging/python/ops', profile,
                    ignore=shutil.ignore_patterns('build', 'dist', '*.egg-info', '__pycache__'))
    package = source/'ndnsf_distributed_inference/ops'
    package.mkdir(parents=True)
    (package/'__init__.py').write_text('')
    result = subprocess.run([sys.executable, '-m', 'pip', 'wheel', '--no-deps',
        '--no-build-isolation', str(profile), '-w', str(tmp_path/'wheels')],
        capture_output=True, text=True, timeout=60)
    assert result.returncode != 0
    assert 'OPS_CONSOLE_LAUNCHER_MISSING' in result.stdout + result.stderr
    assert not list((tmp_path/'wheels').glob('ndnsf_di_ops-*.whl'))


@pytest.fixture
def deployment(tmp_path):
    for name in ("trust.conf", "controller.cert", "policy.json", "plan.json", "manifest.json",
                 "tokenizer.json", "key.pem", "input.bin", "options.json"):
        (tmp_path / name).write_bytes(b"configuration path fixture\n")
    prefix = tmp_path / "release"
    ledger = {"schema": 1, "files": {}}
    for relative in (
            "bin/App_ServiceController", "bin/DI_NativeArtifactAuthority", "bin/DI_NativeRequester",
            "bin/di-native-provider", "bin/DistributedRepoServer", "bin/ndnsf-identity-check",
            "libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker", "lib/libndn-service-framework.so",
            "libexec/ndnsf-di/ndnsf-di-device-query",
            "lib/libndnsf-distributed-inference.so"):
        target = prefix / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(b"installed file identity fixture\n")
        target.chmod(0o755)
        ledger["files"][str(target)] = {"installed": {
            "kind": "file", "mode": 0o755, "sha256": hashlib.sha256(target.read_bytes()).hexdigest()}}
    (tmp_path / "installed.json").write_text(json.dumps(ledger))
    actors = []
    for actor_id, kind in (("controller", "controller"), ("authority", "artifact-authority"),
                           ("requester", "requester"), ("repo", "repo"),
                           ("p0", "provider"), ("p1", "provider")):
        home = tmp_path / "credentials" / actor_id
        home.mkdir(parents=True)
        actors.append({"id": actor_id, "kind": kind, "identity": "/test/" + actor_id,
                       "node": "local", "credential_home": str(home.relative_to(tmp_path)),
                       "resources": {"cpus": 1}})
    config = {
        "schema": "ndnsf-di-deployment-v1", "deployment_id": "deployment-test",
        "release": {"prefix": "release", "manifest": "installed.json"},
        "platform": {"kind": "host"},
        "nodes": [{"id": "local", "host": "local", "cpus": 8, "gpu_devices": [],
                   "nfd": {"mode": "managed", "socket": "nfd.sock", "address": "127.0.0.1", "port": 6363}}],
        "actors": actors,
        "network": {"group": "/test/group", "service": "/test/inference",
                    "artifact_service": "/test/grant", "repo_service": "/test/repo-service"},
        "security": {"trust_schema": "trust.conf", "controller_certificate": "controller.cert",
                     "controller_policy": "policy.json"},
        "storage": {**{key: key for key in ("state_root", "evidence_root", "scratch_root", "cache_root", "repo_root")},
                    "max_bytes": 1024 * 1024},
        "model": {"plan": "plan.json", "manifest": "manifest.json", "tokenizer": "tokenizer.json"},
        "requester": {"model_input": {
                          "mode": "source",
                          "repo_target": {"repo_node": "/test/repo-node",
                                          "provider_identity": "/test/repo",
                                          "service_prefix": "/test/repo-service"},
                          "preparation_state_file": "private-model/preparation.json",
                          "private_handle_file": "private-model/handle.json"},
                      "grant": {"requester_private_key_file": "key.pem", "authority_public_key_file": "key.pem",
                                  "protection_epoch": "epoch-1"},
                      "catalog": {"source": {"file": "plan.json"}},
                      "turns": [{"input_file": "input.bin", "options_file": "options.json",
                                 "output_file": "evidence_root/output.json"}]},
        "artifact_authority": {"authority": {
            "authority_private_key_file": "key.pem", "requester_public_key_file": "key.pem",
            "content_key_file": "key.pem", "recipient_public_key_files": {"/test/p0": "key.pem"},
            "allowed_model_manifests": ["sha256:" + "a" * 64], "content_key_id": "key-1",
            "protection_epoch": "epoch-1"}},
    }
    return tmp_path, config


def write_config(root, config):
    path = root / "deployment.json"
    path.write_text(json.dumps(config))
    return path


def test_filesystem_source_cache_uses_existing_native_requester_form(ops, deployment):
    parser, _ = ops
    root, config = deployment
    cache = root / 'shared-source'
    cache.mkdir()
    (cache / 'cache-identity.json').write_text('{}')
    config['requester']['model_input'] = {
        'mode': 'source-cache', 'source_directory': str(cache),
        'source_namespace': 'sha256:' + 'a' * 64}
    frozen = parser.load_deployment(write_config(root, config))
    assert all(a['parameters']['cache-compatibility-source-dir'] == str(cache)
               for a in frozen['actors'] if a['kind'] == 'provider')
    cluster = importlib.import_module('_spec217_ops.cluster')
    actor = next(a for a in frozen['actors'] if a['kind'] == 'requester')
    argv, _ = cluster._native_launch(frozen, actor, root,
        {'boot_id': 'cache-test', 'configuration_sha256': 'b' * 64})
    assert argv[-4:] == ['--input', str(root / 'input.bin'),
                         '--output', str(root / 'evidence_root/output.json')]
    native = json.loads((root / 'requester.json').read_text())
    assert 'model_input' not in native
    assert native['cache_compatibility'] == {
        'enabled': True, 'source_namespace': 'sha256:' + 'a' * 64,
        'source_directory': str(cache)}
    assert native['grant'] == frozen['requester']['grant']
    assert native['turns'] == frozen['requester']['turns']
    assert frozen['requester']['model_input']['mode'] == 'source-cache'


@pytest.mark.parametrize('bad', ['prepare', 'missing-marker', 'namespace', 'publication', 'multipart'])
def test_filesystem_source_cache_rejects_inconsistent_inputs(ops, deployment, bad):
    parser, _ = ops
    root, config = deployment
    cache = root / 'shared-source'
    cache.mkdir()
    if bad != 'missing-marker':
        (cache / 'cache-identity.json').write_text('{}')
    config['requester']['model_input'] = {
        'mode': 'source-cache', 'source_directory': str(cache),
        'source_namespace': 'invalid' if bad == 'namespace' else 'sha256:' + 'a' * 64}
    if bad == 'prepare':
        config['operation'] = 'prepare'
    if bad == 'publication':
        config['requester']['encrypted_repository'] = {'path': 'unused', 'max_bytes': 1024}
    if bad == 'multipart':
        config['requester']['catalog']['publication'] = {'stored_part_material_bytes': 2 << 20}
    message = 'multipart publication requires publish-stored mode' if bad == 'multipart' else None
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))


def configure_gguf_paths(config, root):
    config['actors'] = [row for row in config['actors'] if row['kind'] != 'repo']
    config['network'].pop('repo_service')
    requester = config['requester']
    requester.pop('model_input')
    index = root / 'material-index.json'
    inventory = root / 'role-materials.json'
    metadata = root / 'metadata-only'
    metadata.mkdir()
    for path in (index, inventory):
        path.write_text('{}')
    requester['catalog'] = {
        'splitter': {'kind': 'DEEPSEEK_V41_GGUF'},
        'source': {'gguf_material_index': str(index), 'gguf_role_index': str(inventory),
                   'gguf_metadata_directory': str(metadata)},
    }
    roles = []
    for actor in config['actors']:
        if actor['kind'] != 'provider':
            continue
        role = 'Stage' + actor['id'][-1]
        actor.setdefault('parameters', {})['roles'] = role
        stage = root / ('shards-' + role)
        stage.mkdir()
        roles.append(dict(role=role, kind='gguf', backend='deepseek-v41-gguf-cpu',
                          metadata=dict(ggufMaterialIndex=str(index), ggufRoleIndex=str(inventory),
                                        ggufShardDirectory=str(stage))))
    (root / 'manifest.json').write_text(json.dumps({'services': [
        {'name': config['network']['service'], 'artifacts': roles}]}))
    return index, inventory, metadata, roles


@pytest.mark.parametrize('explicit_source', [False, True])
def test_local_gguf_uses_native_requester_without_repo(ops, deployment, explicit_source):
    parser, _ = ops
    root, config = deployment
    index, inventory, metadata, _ = configure_gguf_paths(config, root)
    requester = config['requester']
    if explicit_source:
        requester['model_input'] = {'mode': 'source'}
    requester['catalog']['source'] = dict(gguf_material_index=index.name, gguf_role_index=inventory.name,
                                         gguf_metadata_directory=metadata.name)
    frozen = parser.load_deployment(write_config(root, config))
    cluster = importlib.import_module('_spec217_ops.cluster')
    actor = next(a for a in frozen['actors'] if a['kind'] == 'requester')
    argv, _ = cluster._native_launch(frozen, actor, root,
        {'boot_id': 'gguf-test', 'configuration_sha256': 'a' * 64})
    assert argv == [str(root / 'release/bin/DI_NativeRequester'), '--config',
                    str(root / 'requester.json')]
    native = json.loads((root / 'requester.json').read_text())
    assert native['catalog']['source'] == dict(gguf_material_index=str(index),
        gguf_role_index=str(inventory), gguf_metadata_directory=str(metadata))
    assert {'model_input', 'cache_compatibility', 'model_repository'}.isdisjoint(native)
    assert all('cache-compatibility-source-dir' not in actor.get('parameters', {})
               for actor in frozen['actors'])
    assert not (root / 'private-model').exists()


@pytest.mark.parametrize(('change', 'message'), [
    ('repo', 'local GGUF requires source mode'),
    ('stored', 'local GGUF requires source mode'),
    ('onnx', 'local GGUF uses a material index'),
    ('missing-index', 'gguf_role_index:required input is unavailable'),
])
def test_local_gguf_rejects_conflicting_model_inputs(ops, deployment, change, message):
    parser, _ = ops
    root, config = deployment
    _, inventory, _, _ = configure_gguf_paths(config, root)
    requester = config['requester']
    if change == 'repo':
        requester['model_repository'] = {}
    elif change == 'stored':
        requester['model_input'] = {'mode': 'stored'}
    elif change == 'onnx':
        requester['catalog']['source']['file'] = 'plan.json'
    else:
        inventory.unlink()
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))


def test_filesystem_source_cache_only_objects_are_writable_in_requester_container(node_container):
    config, _, _, capture, run = node_container
    cache = Path(config['model']['plan']).parent / 'shared-source'
    (cache / 'payloads').mkdir(parents=True)
    cache.chmod(0o700)
    (cache / 'cache-identity.json').write_text('{}')
    graph = cache / 'payloads/graph.onnx'
    graph.write_bytes(b'graph')
    config['requester']['model_input'] = {
        'mode': 'source-cache', 'source_directory': str(cache),
        'source_namespace': 'sha256:' + 'a' * 64}
    config['requester']['catalog']['source'] = {'file': str(graph)}
    result = run('--actor', 'requester')
    assert result.returncode == 0, result.stderr
    argv = json.loads(capture.read_text())['argv']
    assert str(cache) + ':' + str(cache) + ':ro' in argv
    assert str(cache / 'objects') + ':' + str(cache / 'objects') + ':rw' in argv
    assert str(graph) + ':' + str(graph) + ':ro' in argv
    assert str(cache) + ':' + str(cache) + ':rw' not in argv


def test_slurm_repo_benchmark_defaults_to_one_job_local_store(ops, deployment):
    parser, _ = ops
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = deployment
    config['operation'] = 'repo-benchmark'
    _tiger_config(root, config)
    config['requester'].pop('model_input', None)
    config['repo_benchmark'] = dict(source='/tmp/input.bin', sha256='a' * 64,
                                    bytes=500_000_000, repetitions=1)
    config['repo_benchmark']['manifest-segment-bytes'] = '8400'
    with pytest.raises(parser.DeploymentConfigError, match='repo_benchmark.manifest-segment-bytes'):
        parser.load_deployment(write_config(root, config))
    del config['repo_benchmark']['manifest-segment-bytes']
    previous = config['storage'].pop('repo_root')
    frozen = parser.load_deployment(write_config(root, config))
    expected = Path('/tmp') / ('ndnsf-repo-' + config['deployment_id'])
    assert frozen['storage']['repo_root'] == str(expected)
    actor = next(row for row in frozen['actors'] if row['kind'] == 'repo')
    for cpus in (1, 8):
        actor['resources']['cpus'] = cpus
        argv, env = cluster._native_launch(frozen, actor, root,
            dict(boot_id='a' * 32, configuration_sha256='b' * 64))
        assert env['NDNSF_HANDLER_THREADS'] == str(min(5, cpus))
        assert Path(argv[argv.index('--database') + 1]) == expected / (actor['id'] + '.sqlite')
    config['storage']['repo_root'] = previous
    assert parser.load_deployment(write_config(root, config))['storage']['repo_root'] == previous


def test_durable_deployment_requires_explicit_repo_storage(ops, deployment):
    parser, _ = ops
    root, config = deployment
    del config['storage']['repo_root']
    with pytest.raises(parser.DeploymentConfigError, match='storage:missing fields repo_root'):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize('phase', ['write', 'read-first', 'read-repeat'])
def test_repo_benchmark_container_mounts_only_phase_inputs(node_container, monkeypatch, phase):
    config, _, _, _, _ = node_container
    container = importlib.import_module('_spec217_ops.container')
    root = Path(config['model']['plan']).parent
    frozen = root / 'operation' / 'configuration.json'
    frozen.write_text('{}')
    source = root / 'benchmark-payload.bin'
    config['operation'] = 'repo-benchmark'
    config['repo_benchmark'] = {'source': str(source)}
    config['requester'] = {}
    requester = next(actor for actor in config['actors'] if actor['kind'] == 'requester')
    actor_evidence = frozen.parent / 'actors' / requester['id']
    reference = actor_evidence / 'benchmark-references' / 'round-1.reference.json'
    monkeypatch.setenv('NDNSF_BENCHMARK_PHASE', phase)
    monkeypatch.setenv('NDNSF_BENCHMARK_ROUND', '1')
    monkeypatch.setenv('NDNSF_BENCHMARK_REFERENCE', str(reference))
    if phase == 'write':
        source.write_bytes(b'fixture payload')
    else:
        container.cluster._private_directory(reference.parent)
        reference.write_text('{}')
    _, _, _, mounts, _ = container.role_mounts(
        config, frozen, requester, phase_id='round-1.' + phase)
    assert actor_evidence not in mounts
    if phase == 'write':
        assert mounts[source] == 'ro' and mounts[reference.parent] == 'rw'
        assert reference not in mounts
    else:
        assert mounts[reference] == 'ro'
        assert source not in mounts and reference.parent not in mounts
    monkeypatch.setenv('NDNSF_BENCHMARK_REFERENCE', str(source))
    with pytest.raises(container.cluster.ClusterError, match='BENCHMARK_REFERENCE_MISMATCH'):
        container.role_mounts(config, frozen, requester, phase_id='round-1.' + phase)


def test_filesystem_source_cache_is_read_only_in_provider_container(node_container):
    config, _, _, capture, run = node_container
    cache = Path(config['model']['plan']).parent / 'shared-source'
    cache.mkdir()
    provider = next(a for a in config['actors'] if a['id'] == 'p0')
    provider['parameters']['cache-compatibility-source-dir'] = str(cache)
    result = run('--actor', 'p0')
    assert result.returncode == 0, result.stderr
    argv = json.loads(capture.read_text())['argv']
    assert str(cache) + ':' + str(cache) + ':ro' in argv


@pytest.mark.parametrize('actor_id', ['requester', 'p0', 'p1'])
def test_local_gguf_mounts_each_native_roles_staged_inputs(node_container, actor_id):
    config, _, _, capture, run = node_container
    root = Path(config['model']['plan']).parent
    index, inventory, metadata, roles = configure_gguf_paths(config, root)
    result = run('--actor', actor_id)
    assert result.returncode == 0, result.stderr
    argv = json.loads(capture.read_text())['argv']
    directories = [metadata, *(Path(row['metadata']['ggufShardDirectory']) for row in roles)]
    selected = directories[['requester', 'p0', 'p1'].index(actor_id)]
    for path in [index, inventory, selected]:
        assert f'{path}:{path}:ro' in argv
        assert f'{path}:{path}:rw' not in argv
    for path in set(directories) - {selected}:
        assert not any(token.startswith(str(path) + ':') for token in argv)


def test_local_gguf_rejects_missing_staged_role_directory(node_container):
    config, _, _, capture, run = node_container
    root = Path(config['model']['plan']).parent
    _, _, _, roles = configure_gguf_paths(config, root)
    missing = Path(roles[1]['metadata']['ggufShardDirectory'])
    missing.rmdir()
    result = run('--actor', 'p1')
    assert result.returncode != 0
    assert 'CONTAINER_INPUT_DIRECTORY_MISSING:' + str(missing) in result.stderr
    assert not capture.exists()


@pytest.mark.parametrize('actor', ['requester', 'p0'])
@pytest.mark.parametrize('use_local_objects', (False, True))
def test_node_local_source_cache_mounts(node_container, actor, use_local_objects):
    config, _, _, capture, run = node_container
    root = Path(config['model']['plan']).parent
    cache, local = root / 'shared-source', root / 'local-payloads'
    cache.mkdir(mode=0o700)
    (cache / 'payloads').mkdir(mode=0o700)
    (cache / 'objects').mkdir(mode=0o700)
    (cache / 'cache-identity.json').write_text('{}')
    local.mkdir(mode=0o700)
    objects = root / 'local-objects'
    objects.mkdir(mode=0o700)
    config['platform']['source_cache_payloads'] = str(local)
    if use_local_objects:
        config['platform']['source_cache_objects'] = str(objects)
    config['requester']['model_input'] = {
        'mode': 'source-cache', 'source_directory': str(cache),
        'source_namespace': 'sha256:' + 'a' * 64}
    config['requester']['catalog']['source'] = {}
    provider = next(a for a in config['actors'] if a['id'] == 'p0')
    provider['parameters']['cache-compatibility-source-dir'] = str(cache)
    result = run('--actor', actor)
    assert result.returncode == 0, result.stderr
    argv = json.loads(capture.read_text())['argv']
    assert argv.index(f'{cache}:{cache}:ro') < argv.index(f'{local}:{cache / "payloads"}:ro')
    if use_local_objects:
        mode = 'rw' if actor == 'requester' else 'ro'
        assert argv.index(f'{cache}:{cache}:ro') < argv.index(f'{objects}:{cache / "objects"}:{mode}')
    shared_write = f'{cache / "objects"}:{cache / "objects"}:rw'
    assert (shared_write in argv) == (actor == 'requester' and not use_local_objects)
    assert f'{local}:{local}:ro' not in argv


@pytest.mark.parametrize('part', ('payloads', 'objects'))
@pytest.mark.parametrize('mutation', ('populated', 'overlap', 'missing'))
def test_node_local_source_cache_rejects_conflicts(node_container, part, mutation):
    config, _, _, _, run = node_container
    root = Path(config['model']['plan']).parent
    cache, local = root / 'shared-source', root / 'local-payloads'
    cache.mkdir(mode=0o700)
    target = cache / part
    target.mkdir(mode=0o700)
    (cache / 'cache-identity.json').write_text('{}')
    config['requester']['model_input'] = {
        'mode': 'source-cache', 'source_directory': str(cache),
        'source_namespace': 'sha256:' + 'a' * 64}
    if mutation == 'populated':
        local.mkdir()
        (target / 'graph').write_text('original')
        error = f'CONTAINER_SOURCE_{part.upper()}_TARGET_INVALID'
    if mutation == 'overlap':
        local = cache
        error = f'CONTAINER_SOURCE_{part.upper()}_OVERLAP'
    if mutation == 'missing':
        error = 'CONTAINER_INPUT_DIRECTORY_MISSING'
    config['platform']['source_cache_' + part] = str(local)
    result = run('--actor', 'requester')
    assert result.returncode != 0
    assert error in result.stderr


@pytest.mark.parametrize('canonical', [False, True])
@pytest.mark.parametrize('external', [False, True])
def test_model_repository_binds_declared_independent_repo(ops, deployment, canonical, external):
    parser, _ = ops
    root, config = deployment
    actor = {'id': 'model-repo', 'kind': 'repo',
             'identity': '/test/model-repo', 'external': external}
    if not external:
        (root / 'credentials/model-repo').mkdir()
        actor.update(node='local', credential_home='credentials/model-repo', resources={'cpus': 1})
    config['actors'] = [item for item in config['actors'] if item['kind'] != 'repo'] + [actor]
    config['network']['repo_service'] = '/test/repo-service'
    target = dict(repo_node='/logical/repo' if external else actor['identity'],
                  provider_identity='/test/model-repo',
                  service_prefix='/test/repo-service')
    if canonical:
        target = {k: '/8=' + v[1:].replace('/', '/8=') for k, v in target.items()}
    config['requester']['model_input']['repo_target'] = target
    result = parser.load_deployment(write_config(root, config))
    assert result['requester']['model_input']['repo_target']['service_prefix'] == '/test/repo-service'


@pytest.mark.parametrize('case', ['undeclared', 'service', 'unknown_field'])
def test_model_repository_rejects_unbound_target(ops, deployment, case):
    parser, _ = ops
    root, config = deployment
    config['actors'] = [item for item in config['actors'] if item['kind'] != 'repo'] + [
        {'id': 'model-repo', 'kind': 'repo', 'identity': '/test/model-repo', 'external': True}]
    config['network']['repo_service'] = '/test/repo-service'
    target = dict(repo_node='/logical/repo', provider_identity='/test/model-repo',
                  service_prefix='/test/repo-service')
    if case == 'undeclared':
        target['provider_identity'] = '/test/missing'
    elif case == 'service':
        target['service_prefix'] = '/test/wrong-service'
    else:
        target['fallback'] = True
    config['requester']['model_input']['repo_target'] = target
    with pytest.raises(ValueError):
        parser.load_deployment(write_config(root, config))


def test_authority_requester_registry_retains_independent_consumer_keys(ops, deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    authority = config['artifact_authority']['authority']
    authority.pop('requester_public_key_file')
    requester = next(a['identity'] for a in config['actors'] if a['kind'] == 'requester')
    authority['requester_public_key_files'] = {requester: 'key.pem', '/future/user': 'key.pem'}
    result = module.load_deployment(write_config(root, config))
    actual = result['artifact_authority']['authority']
    assert actual['requester_public_key_files'] == {
        requester: str(root / 'key.pem'), '/future/user': str(root / 'key.pem')}
    assert 'requester_identity' not in actual
    assert 'requester_public_key_file' not in actual


@pytest.mark.parametrize('case, expected', [
    ('mixed', 'conflicts with legacy'),
    ('missing-current', 'current requester is not authorized'),
    ('empty', 'expected 1 to 4096'),
    ('missing-key', 'unavailable'),
    ('duplicate-name', 'duplicate canonical requester'),
])
def test_authority_requester_registry_rejects_invalid_policy(ops, deployment, case, expected):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    authority = config['artifact_authority']['authority']
    old = authority.pop('requester_public_key_file')
    requester = next(a['identity'] for a in config['actors'] if a['kind'] == 'requester')
    authority['requester_public_key_files'] = {requester: old}
    if case == 'mixed':
        authority['requester_public_key_file'] = old
    elif case == 'missing-current':
        authority['requester_public_key_files'] = {'/other': old}
    elif case == 'empty':
        authority['requester_public_key_files'] = {}
    elif case == 'missing-key':
        authority['requester_public_key_files'][requester] = 'absent.pem'
    elif case == 'duplicate-name':
        alias = '/' + '/'.join('8=' + component for component in requester.split('/') if component)
        assert alias != requester
        authority['requester_public_key_files'][alias] = old
    with pytest.raises(module.DeploymentConfigError, match=expected):
        module.load_deployment(write_config(root, config))


def test_prepare_projection_is_frozen_without_provider_or_gpu_roles(ops, deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    allocation = importlib.import_module('_spec217_ops.allocation')
    root, config = deployment
    config['requester']['request'] = {'provider_names': ['/test/p0', '/test/p1']}
    config['requester']['fixed_placement'] = {'role_providers': {'stage0': '/test/p0'}}
    original = module.load_deployment(write_config(root, config))
    before = copy.deepcopy(original)
    projected = module.preparation_deployment(original)
    assert original == before
    assert projected['operation'] == 'prepare'
    assert not any(actor['kind'] == 'provider' for actor in projected['actors'])
    assert not any(node['gpu_devices'] for node in projected['nodes'])
    assert 'provider_names' not in projected['requester']['request']
    assert 'fixed_placement' not in projected['requester']
    assert projected['model'] == original['model']
    assert projected['storage'] == original['storage']
    frozen = module.load_deployment(write_config(root, projected))
    assert not any(role['kind'] == 'provider' for role in allocation._roles(frozen))
    cluster = importlib.import_module('_spec217_ops.cluster')
    requester = next(actor for actor in frozen['actors'] if actor['kind'] == 'requester')
    directory = root / 'rendered'
    directory.mkdir()
    argv, env = cluster._native_launch(frozen, requester, directory,
        dict(boot_id='a' * 32, configuration_sha256='b' * 64))
    assert argv[-1] == '--prepare-only'
    assert Path(argv[0]).name == 'DI_NativeRequester'
    assert env['CUDA_VISIBLE_DEVICES'] == ''
    assert env['LD_LIBRARY_PATH'] == str(Path(frozen['release']['prefix']) / 'lib')
    assert not (root / 'evidence_root').exists()
    frozen.pop('operation')
    with pytest.raises(module.DeploymentConfigError, match='requires providers'):
        module.load_deployment(write_config(root, frozen))


def test_source_preparation_preserves_native_recovery_inputs(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config['requester']['catalog']['source'] = {
        'file': 'absent-model.onnx', 'initializer_file': 'absent-model.data'}
    result = parser.load_deployment(write_config(root, config))
    model_input = result['requester']['model_input']
    assert model_input['mode'] == 'source'
    assert model_input['repo_target']['repo_node'] == '/test/repo-node'
    assert model_input['private_handle_file'] == str(root / 'private-model/handle.json')
    assert model_input['preparation_state_file'] == str(root / 'private-model/preparation.json')
    # Only native recovery can decide whether this source factory must run.
    assert result['requester']['catalog']['source']['file'] == str(root / 'absent-model.onnx')
    assert not (root / 'private-model').exists()


@pytest.mark.parametrize('field', ['repo_target', 'preparation_state_file', 'private_handle_file'])
def test_source_preparation_rejects_missing_native_publication_fields(ops, deployment, field):
    parser, _ = ops
    root, config = deployment
    config['requester']['model_input'].pop(field)
    with pytest.raises(ValueError):
        parser.load_deployment(write_config(root, config))
    assert not (root / 'private-model').exists()


def _stored_deployment(deployment, *, prepare):
    root, original = deployment
    config = copy.deepcopy(original)
    repo = next(actor for actor in config['actors'] if actor['kind'] == 'repo')
    repo['identity'] = '/test/repo-provider'
    config['network']['repo_service'] = '/test/repo-service'
    model_input = dict(mode='publish-stored' if prepare else 'stored',
        repo_target=dict(repo_node='/test/repo-node', provider_identity='/test/repo-provider',
                         service_prefix='/test/repo-service'),
        private_handle_file='private-model/handle.json')
    config['requester']['model_input'] = model_input
    if prepare:
        config['operation'] = 'prepare'
        config['actors'] = [a for a in config['actors']
                            if a['kind'] not in ('provider', 'artifact-authority')]
        config['artifact_authority'] = {}
        config['model'] = {}
        config['requester'].pop('grant')
        config['requester'].pop('turns')
        model_input['preparation_state_file'] = 'private-model/preparation.json'
    else:
        config['requester']['catalog']['source'].pop('file')
        parent = root / 'private-model'
        parent.mkdir(mode=0o700)
        (parent / 'handle.json').write_text('private handle fixture; native parser not exercised')
        (parent / 'handle.json').chmod(0o600)
    return root, config


@pytest.mark.parametrize('adapter, allowed', [
    ('gguf-llama-chat', True), ('gguf-llama-folder', False),
])
def test_gguf_folder_publication_uses_native_stored_prepare(ops, deployment, adapter, allowed):
    parser, _ = ops
    root, config = _stored_deployment(deployment, prepare=True)
    folder = root / 'gguf-publication-source'
    folder.mkdir()
    requester = config['requester']
    requester['catalog'] = {
        'source': {'gguf_folder': folder.name},
        'splitter': {'kind': 'GGUF_FOLDER'},
        'model': {'adapter': {'name': adapter}},
    }
    path = write_config(root, config)
    if not allowed:
        with pytest.raises(parser.DeploymentConfigError, match='requester.model_input:unknown fields'):
            parser.load_deployment(path)
        return
    frozen = parser.load_deployment(path)
    assert frozen['requester']['catalog']['source']['gguf_folder'] == str(folder)
    assert frozen['requester']['model_input']['mode'] == 'publish-stored'
    cluster = importlib.import_module('_spec217_ops.cluster')
    output = root / 'rendered'
    output.mkdir()
    actor = next(actor for actor in frozen['actors'] if actor['kind'] == 'requester')
    argv, _ = cluster._native_launch(frozen, actor, output,
                                     dict(boot_id='a' * 32, configuration_sha256='b' * 64))
    assert argv[-1] == '--prepare-only'


def test_stored_gguf_chat_uses_source_free_catalog(ops, deployment):
    parser, _ = ops
    root, config = _stored_deployment(deployment, prepare=False)
    catalog = config['requester']['catalog']
    catalog['splitter'] = {'kind': 'GGUF_FOLDER'}
    catalog['model'] = {'adapter': {'name': 'gguf-llama-chat'}}
    catalog.pop('publication', None)
    path = write_config(root, config)
    frozen = parser.load_deployment(path)
    assert frozen['requester']['model_input']['mode'] == 'stored'
    assert 'gguf_folder' not in frozen['requester']['catalog']['source']
    catalog['source']['gguf_folder'] = 'unadmitted-folder'
    with pytest.raises(parser.DeploymentConfigError, match='stored mode cannot use a local GGUF'):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize('with_tokenizer', [False, True])
def test_direct_stored_preparation_needs_no_inference_credentials_or_turns(
        ops, deployment, with_tokenizer):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = _stored_deployment(deployment, prepare=True)
    if with_tokenizer:
        tokenizer = root / 'tokenizer.json'
        tokenizer.write_text('{}')
        digest = 'sha256:' + hashlib.sha256(tokenizer.read_bytes()).hexdigest()
        config['requester']['catalog'].setdefault('publication', {})['tokenizer_digest'] = digest
        config['requester'].setdefault('request', {}).update(
            tokenizer_digest=digest, tokenizer_file=tokenizer.name)
        config = module.preparation_deployment(config)
    frozen = module.load_deployment(write_config(root, config))
    if with_tokenizer:
        assert frozen['requester']['request']['tokenizer_file'] == str(tokenizer)
    assert frozen['model'] == {} and frozen['artifact_authority'] == {}
    assert 'grant' not in frozen['requester'] and 'turns' not in frozen['requester']
    assert not (root / 'private-model').exists()
    directory = root / 'rendered'
    directory.mkdir()
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    requester = next(a for a in frozen['actors'] if a['kind'] == 'requester')
    argv, _ = cluster._native_launch(frozen, requester, directory, state)
    assert argv[-1] == '--prepare-only'
    assert (root / 'private-model').stat().st_mode & 0o777 == 0o700
    repo = next(a for a in frozen['actors'] if a['kind'] == 'repo')
    argv, _ = cluster._native_launch(frozen, repo, directory, state)
    assert argv[argv.index('--repo-node') + 1] == '/test/repo-node'
    assert argv[argv.index('--provider-identity') + 1] == '/test/repo-provider'
    assert not (root / 'evidence_root').exists()


@pytest.mark.parametrize('publication_ms, message', [
    (None, 'required for multipart publication'),
    (0, 'expected integer'),
    (True, 'expected integer'),
    (86400001, 'exceeds 24 hours'),
    (1800000, None),
])
def test_multipart_stored_preparation_has_independent_publication_timeout(
        ops, deployment, publication_ms, message):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = _stored_deployment(deployment, prepare=True)
    requester = config['requester']
    requester['catalog']['publication'] = {'stored_part_material_bytes': 2 << 20}
    requester['limits'] = {'bootstrap_ms': 600000}
    if publication_ms is not None:
        requester['limits']['publication_ms'] = publication_ms
    path = write_config(root, config)
    if message is not None:
        with pytest.raises(module.DeploymentConfigError, match=message):
            module.load_deployment(path)
        assert not (root / 'private-model').exists()
    else:
        frozen = module.load_deployment(path)
        assert frozen['requester']['limits'] == requester['limits']
        assert frozen['requester']['catalog']['publication'] == requester['catalog']['publication']


@pytest.mark.parametrize('timeout', [None, 30000, 2147483647])
def test_repo_operation_budget_reaches_native_launch(ops, deployment, timeout):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = _stored_deployment(deployment, prepare=True)
    repo = next(actor for actor in config['actors'] if actor['kind'] == 'repo')
    if timeout is not None:
        repo.setdefault('parameters', {})['request-timeout-ms'] = timeout
    frozen = module.load_deployment(write_config(root, config))
    actor = next(actor for actor in frozen['actors'] if actor['kind'] == 'repo')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    argv, _ = cluster._native_launch(frozen, actor, root, state)
    if timeout is None:
        assert '--request-timeout-ms' not in argv
    else:
        assert argv.count('--request-timeout-ms') == 1
        assert argv[argv.index('--request-timeout-ms') + 1] == str(timeout)


@pytest.mark.parametrize('parameters', [
    {'request-timeout-ms': value} for value in (0, 250, -1, True, '30000', 2147483648)
] + [{'request_timeout_ms': 30000}])
def test_repo_operation_budget_rejects_invalid_before_launch(ops, deployment, parameters):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = _stored_deployment(deployment, prepare=True)
    repo = next(actor for actor in config['actors'] if actor['kind'] == 'repo')
    repo['parameters'] = parameters
    with pytest.raises(ValueError, match='repo.parameters'):
        module.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()
    assert not (root / 'evidence_root').exists()


@pytest.mark.parametrize('kind', ['requester', 'repo', 'provider', 'artifact-authority'])
@pytest.mark.parametrize('period', [None, 1, 1000, 3600000])
def test_periodic_sync_setting_reaches_native_before_role_launch(
        ops, deployment, monkeypatch, kind, period):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = deployment
    actor = next(row for row in config['actors'] if row['kind'] == kind)
    params = actor.setdefault('parameters', {})
    if period is not None:
        params['core-svs-periodic-sync-ms'] = period
    if kind == 'provider':
        (root / 'trust-root-registry-v1.json').write_text('{}')
        (root / 'recipients.json').write_text(json.dumps({actor['identity']: 'key.pem'}))
        params.update({'grant-authority-public-key': 'key.pem',
                       'recipient-key-map': 'recipients.json'})
    path = write_config(root, config)
    frozen = module.load_deployment(path)
    identity = module.check_deployment(path)['configuration_digest']
    normalized = next(row for row in frozen['actors'] if row['id'] == actor['id'])
    before = copy.deepcopy(frozen)
    monkeypatch.setenv('NDNSF_SVS_PERIODIC_SYNC_MS', 'untrusted-shell-value')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    argv, env = cluster._native_launch(frozen, normalized, root, state)
    assert env.get('NDNSF_SVS_PERIODIC_SYNC_MS') == (str(period) if period is not None else None)
    assert '--core-svs-periodic-sync-ms' not in argv
    assert frozen == before
    if period is not None:
        assert normalized['parameters']['core-svs-periodic-sync-ms'] == period
        params['core-svs-periodic-sync-ms'] = period + 1 if period < 3600000 else 999
        assert module.check_deployment(write_config(root, config))['configuration_digest'] != identity


@pytest.mark.parametrize('requested', [None, False, True])
def test_ort_profiles_require_explicit_provider_setting(ops, deployment, monkeypatch, requested):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = deployment
    provider = next(row for row in config['actors'] if row['kind'] == 'provider')
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({provider['identity']: 'key.pem'}))
    params = provider.setdefault('parameters', {})
    params.update({'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'})
    if requested is not None:
        params['capture-ort-profiles'] = requested
    frozen = module.load_deployment(write_config(root, config))
    provider = next(row for row in frozen['actors'] if row['id'] == provider['id'])
    monkeypatch.setenv('NDNSF_DI_ORT_PROFILE_PREFIX', '/outside/run')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64, runtime_timing=True)
    argv, env = cluster._native_launch(frozen, provider, root, state)
    expected = str(root / (provider['id'] + '-ort-profile')) if requested else None
    assert env.get('NDNSF_DI_ORT_PROFILE_PREFIX') == expected
    assert '--capture-ort-profiles' not in argv


@pytest.mark.parametrize('requested', [None, False, True])
def test_gguf_block_capture_launch_requires_complete_capture_and_forwards_quota(
        ops, deployment, requested):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = deployment
    provider = next(row for row in config['actors'] if row['kind'] == 'provider')
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({provider['identity']: 'key.pem'}))
    params = provider.setdefault('parameters', {})
    params.update({'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'})
    if requested is True:
        params.update({'capture-gguf-blocks': True,
                       'capture-complete-kv-state': True,
                       'capture-logits-output': 'h.20,pre_mix.20',
                       'capture-max-request-bytes': 256 << 20})
    elif requested is False:
        params['capture-gguf-blocks'] = False
    frozen = module.load_deployment(write_config(root, config))
    provider = next(row for row in frozen['actors'] if row['id'] == provider['id'])
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    argv, _ = cluster._native_launch(frozen, provider, root, state)
    capture_flags = ('--capture-gguf-blocks', '--capture-complete-kv-state',
                     '--capture-logits-output', '--capture-max-request-bytes')
    for flag in capture_flags:
        assert (flag in argv) is (requested is True)
    if requested is True:
        assert argv[argv.index('--capture-logits-output') + 1] == 'h.20,pre_mix.20'
        assert argv[argv.index('--capture-max-request-bytes') + 1] == str(256 << 20)
        assert '--statistics-file' in argv


@pytest.mark.parametrize('value', [0, -1, True, 1.0, '1000', 3600001])
def test_periodic_sync_setting_rejects_invalid_values(ops, deployment, value):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    actor = next(row for row in config['actors'] if row['kind'] == 'repo')
    actor.setdefault('parameters', {})['core-svs-periodic-sync-ms'] = value
    with pytest.raises(ValueError, match='core-svs-periodic-sync-ms'):
        module.load_deployment(write_config(root, config))


@pytest.mark.parametrize('external', [False, True])
def test_periodic_sync_setting_rejects_nonconsumer_actors(ops, deployment, external):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    actor = next(row for row in config['actors'] if row['kind'] == ('repo' if external else 'controller'))
    if external:
        for field in ('node', 'credential_home', 'resources'):
            actor.pop(field)
        actor['external'] = True
    actor['parameters'] = {'core-svs-periodic-sync-ms': 1000}
    with pytest.raises(ValueError, match='external references|core-svs-periodic-sync-ms'):
        module.load_deployment(write_config(root, config))


@pytest.mark.parametrize('timing', [False, True])
def test_periodic_sync_setting_survives_file_benchmark_requester(ops, deployment, monkeypatch,
                                                               timing):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = _stored_deployment(deployment, prepare=True)
    actor = next(row for row in config['actors'] if row['kind'] == 'requester')
    actor['parameters'] = {'core-svs-periodic-sync-ms': 1000}
    frozen = module.load_deployment(write_config(root, config))
    actor = next(row for row in frozen['actors'] if row['kind'] == 'requester')
    before = copy.deepcopy(frozen)
    monkeypatch.setenv('NDNSF_SVS_PERIODIC_SYNC_MS', '30000')
    argv, env = cluster._native_launch(frozen, actor, root,
        dict(boot_id='a' * 32, configuration_sha256='b' * 64, runtime_timing=timing),
        repo_benchmark=dict(source='/input.bin', sha256='a' * 64,
                            signing_certificate='/test/KEY/data/issuer/v=1',
                            file_bytes=20_000_000_000))
    assert Path(argv[0]).name == 'ndnsf-repo-file-benchmark'
    assert argv[argv.index('--authentication') + 1] == 'manifest'
    assert argv[argv.index('--signing-certificate') + 1] == '/test/KEY/data/issuer/v=1'
    assert argv[argv.index('--file-bytes') + 1] == '20000000000'
    assert env['NDNSF_SVS_PERIODIC_SYNC_MS'] == '1000'
    assert env.get('NDNSF_REPO_SOURCE_TIMING') == ('1' if timing else None)
    assert '--core-svs-periodic-sync-ms' not in argv
    assert frozen == before


def test_repo_benchmark_audit_tags_are_distinct_across_restarts(ops):
    allocation = importlib.import_module('_spec217_ops.allocation')
    tags = {allocation._audit_tag('repo-node', 'repo', phase_id=phase)
            for phase in (None, 'incarnation-1', 'incarnation-2', 'incarnation-3')}
    assert len(tags) == 4


@pytest.mark.parametrize('phase', ['write', 'read-first', 'read-repeat'])
@pytest.mark.parametrize(('file_bytes', 'rounds'), [(500_000_000, 3), (20_000_000_000, 1)])
def test_frozen_repo_benchmark_translates_only_current_phase_options(
        ops, deployment, phase, file_bytes, rounds):
    parser, _ = ops
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = deployment
    config['operation'] = 'repo-benchmark'
    _tiger_config(root, config)
    config['requester'].pop('model_input', None)
    repo = next(row for row in config['actors'] if row['kind'] == 'repo')
    repo['parameters'] = {'handler-threads': 1, 'manifest-fetch-face': 'dedicated',
                          'manifest-source-window': 40}
    settings = {
        'source': str(root / 'input.bin'), 'sha256': 'a' * 64, 'bytes': file_bytes,
        'repetitions': rounds, 'manifest-segment-bytes': '7000',
        'manifest-insert': 'compact', 'manifest-write-slots': '5',
        'manifest-read-pipeline': 'quad', 'manifest-read-total-window': '64',
        'manifest-owner-claims': 'targeted',
    }
    if file_bytes == 20_000_000_000:
        settings['source_recipe'] = 'shake256-v1'
    config['repo_benchmark'] = settings
    frozen = parser.load_deployment(write_config(root, config))
    assert frozen['repo_benchmark']['authentication'] == 'manifest'
    assert frozen['repo_benchmark'].get('source_recipe') == settings.get('source_recipe')
    assert next(row for row in frozen['actors'] if row['kind'] == 'repo')['parameters'] == (
        repo['parameters'])
    actor = next(row for row in frozen['actors'] if row['kind'] == 'requester')
    benchmark = dict(frozen['repo_benchmark'], phase=phase, reference='/benchmark/reference',
                     file_bytes=frozen['repo_benchmark']['bytes'],
                     target=dict(repo_node='/repo', provider_identity='/repo',
                                 service_prefix='/repo/service'))
    argv, _ = cluster._native_launch(frozen, actor, root,
        dict(boot_id='a' * 32, configuration_sha256='b' * 64), repo_benchmark=benchmark)
    is_write = phase == 'write'
    assert argv[argv.index('--authentication') + 1] == 'manifest'
    assert argv[argv.index('--file-bytes') + 1] == str(file_bytes)
    assert argv[argv.index('--manifest-segment-bytes') + 1] == '7000'
    assert argv[argv.index('--phase') + 1] == ('write' if is_write else 'read')
    for option in ('source', 'manifest-insert', 'manifest-write-slots'):
        assert ('--' + option in argv) is is_write
    for option in ('manifest-read-pipeline', 'manifest-read-total-window', 'manifest-owner-claims'):
        assert ('--' + option in argv) is not is_write
    settings['authentication'] = 'digest'
    with pytest.raises(ValueError, match='requires signed manifest authentication'):
        parser.load_deployment(write_config(root, config))


def test_slurm_rejects_repo_benchmark_options_outside_frozen_config(ops, tmp_path):
    slurm = importlib.import_module('_spec217_ops.slurm')
    source = dict(source='/payload', sha256='a' * 64)
    config = dict(operation='repo-benchmark', repo_benchmark=dict(source, authentication='manifest'))
    state = tmp_path / 'state'
    with pytest.raises(slurm.cluster.ClusterError,
                       match='BENCHMARK_CLI_CONFIGURATION_MISMATCH:manifest-segment-bytes'):
        slurm.up(config, None, state, 60,
                 repo_benchmark=dict(source, authentication='manifest',
                                     **{'manifest-segment-bytes': '8400'}))
    assert not state.exists()


def test_repo_benchmark_preparation_checks_each_job_disk_before_writing(ops, monkeypatch):
    allocation = importlib.import_module('_spec217_ops.allocation')
    mount = dict(source='/dev/nvme0n1p1', fsroot='/99/.99/_tmp')
    monkeypatch.setenv('SLURM_JOB_ID', '99')
    monkeypatch.setattr(allocation.subprocess, 'check_output',
                        lambda *a, **kw: json.dumps(dict(filesystems=[mount])))
    monkeypatch.setattr(allocation.shutil, 'disk_usage', lambda path: SimpleNamespace(free=20))
    writes = []
    monkeypatch.setattr(allocation, '_prepare_benchmark_source', writes.append)
    nfd = dict(mode='managed', port=0)
    prepare = allocation._prepare_benchmark_node
    prepare(nfd, 20, None)
    with pytest.raises(allocation.cluster.ClusterError, match='SCRATCH_TOO_SMALL'):
        prepare(nfd, 19, None, repo_bytes=2)
    with pytest.raises(allocation.cluster.ClusterError, match='SCRATCH_TOO_SMALL'):
        prepare(nfd, 20, dict(bytes=1))
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as occupied:
        occupied.bind(('', 0))
        with pytest.raises(OSError) as exc:
            prepare(dict(nfd, port=occupied.getsockname()[1]), 19, dict(bytes=1))
        assert exc.value.errno == errno.EADDRINUSE
    mount['fsroot'] = '/199/.199/_tmp'
    with pytest.raises(allocation.cluster.ClusterError, match='JOB_TMP_REQUIRED'):
        prepare(nfd, 19, dict(bytes=1))
    assert not writes
    mount['fsroot'] = '/99'
    prepare(nfd, 19, dict(bytes=1))
    assert writes == [dict(bytes=1)]


def test_repo_benchmark_source_fixture_checks_hash_and_never_replaces(ops, tmp_path):
    allocation = importlib.import_module('_spec217_ops.allocation')
    source = tmp_path / 'input' / 'payload.bin'
    reference = hashlib.shake_256(b'NDNSF Spec 271 recovery fixture v1' + bytes(8)).digest(67)
    spec = dict(source=str(source), bytes=len(reference), sha256='a' * 64)
    with pytest.raises(allocation.cluster.ClusterError, match='SOURCE_DIGEST_MISMATCH'):
        allocation._prepare_benchmark_source(spec)
    assert list(source.parent.iterdir()) == []
    spec['sha256'] = hashlib.sha256(reference).hexdigest()
    allocation._prepare_benchmark_source(spec)
    assert source.read_bytes() == reference
    with pytest.raises(FileExistsError):
        allocation._prepare_benchmark_source(spec)
    assert source.read_bytes() == reference
    assert list(source.parent.iterdir()) == [source]


@pytest.mark.parametrize('slurm_benchmark_role', [False, True])
def test_repo_cache_limits_reach_installed_native_actor(ops, deployment, slurm_benchmark_role):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = _stored_deployment(deployment, prepare=True)
    repo = next(actor for actor in config['actors'] if actor['kind'] == 'repo')
    repo['parameters'] = {'cache-bytes': 1 << 30, 'large-object-threshold-bytes': 32 << 20,
                          'manifest-fetch-window': 28, 'manifest-source-window': 40,
                          'manifest-handler': 'reserved', 'manifest-fetch-face': 'dedicated',
                          'manifest-spool': 'bounded-memory',
                          'handler-threads': 1}
    frozen = module.load_deployment(write_config(root, config))
    if slurm_benchmark_role:
        # Slurm binds requester phase arguments to the requester only.
        frozen['operation'] = 'repo-benchmark'
    actor = next(actor for actor in frozen['actors'] if actor['kind'] == 'repo')
    argv, env = cluster._native_launch(frozen, actor, root,
        dict(boot_id='a' * 32, configuration_sha256='b' * 64, runtime_timing=True),
        repo_benchmark=None if slurm_benchmark_role else {})
    assert env['NDNSF_HANDLER_THREADS'] == '1'
    assert env['NDNSF_REPO_SOURCE_TIMING'] == '1'
    for key, value in repo['parameters'].items():
        if key == 'handler-threads':
            continue
        assert argv.count('--' + key) == 1
        assert argv[argv.index('--' + key) + 1] == str(value)


@pytest.mark.parametrize('option', ['cache-bytes', 'large-object-threshold-bytes'])
@pytest.mark.parametrize('value', [0, -1, True, '1073741824', 1 << 64])
def test_repo_cache_limits_reject_invalid_before_launch(ops, deployment, option, value):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = _stored_deployment(deployment, prepare=True)
    repo = next(actor for actor in config['actors'] if actor['kind'] == 'repo')
    repo['parameters'] = {option: value}
    with pytest.raises(ValueError, match='repo.parameters'):
        module.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize(('option', 'value'), [
    ('manifest-fetch-window', -1),
    ('manifest-source-window', 4097),
    ('manifest-fetch-face', 'other'),
    ('manifest-spool', 'other'),
    ('manifest-handler', 'other'),
    ('handler-threads', 0),
    ('handler-threads', 2),
])
def test_repo_manifest_tuning_rejects_invalid_before_launch(ops, deployment, option, value):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = _stored_deployment(deployment, prepare=True)
    repo = next(actor for actor in config['actors'] if actor['kind'] == 'repo')
    repo['resources']['cpus'] = 1
    repo['parameters'] = {option: value}
    with pytest.raises(ValueError, match='repo.parameters.' + option):
        module.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize('value', [1, 'true', None])
@pytest.mark.parametrize('option', ['sample-kv-state-values', 'capture-complete-kv-state',
                                    'capture-gguf-blocks'])
def test_kv_state_probe_requires_boolean_before_launch(ops, deployment, value, option):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    config['actors'][-1].setdefault('parameters', {})[option] = value
    with pytest.raises(ValueError, match=option):
        module.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize(('parameters', 'message'), [
    ({'capture-gguf-blocks': True}, 'capture-complete-kv-state'),
    ({'capture-gguf-blocks': True, 'capture-complete-kv-state': False},
     'capture-complete-kv-state'),
    ({'capture-gguf-blocks': True, 'capture-complete-kv-state': True},
     'capture-logits-output'),
    ({'capture-gguf-blocks': True, 'capture-complete-kv-state': True,
      'capture-logits-output': ''}, 'capture-logits-output'),
    ({'capture-gguf-blocks': True, 'capture-complete-kv-state': True,
      'capture-logits-output': 'logits', 'sample-kv-state-values': True},
     'choose one KV qualification mode'),
    ({'capture-gguf-blocks': True, 'capture-complete-kv-state': True,
      'capture-logits-output': 'logits', 'capture-max-request-bytes': '256'},
     'capture-max-request-bytes'),
    ({'capture-gguf-blocks': True, 'capture-complete-kv-state': True,
      'capture-logits-output': 'logits', 'capture-max-request-bytes': 5 * 1024 ** 3},
     'capture-max-request-bytes'),
])
def test_gguf_block_capture_requires_complete_capture_and_existing_checks(
        ops, deployment, parameters, message):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    config['actors'][-1].setdefault('parameters', {}).update(parameters)
    with pytest.raises(ValueError, match=message):
        module.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize('value', [0, 'true', None, 5 * 1024 ** 3])
def test_capture_request_bound_requires_integer_before_launch(ops, deployment, value):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    parameters = config['actors'][-1].setdefault('parameters', {})
    parameters['capture-complete-kv-state'] = True
    parameters['capture-max-request-bytes'] = value
    with pytest.raises(ValueError, match='capture-max-request-bytes'):
        module.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


def test_sampled_state_allows_only_the_logits_probe(ops, deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    parameters = config['actors'][-1].setdefault('parameters', {})
    parameters.update({'sample-kv-state-values': True, 'capture-logits-output': 'logits'})
    module.load_deployment(write_config(root, config))
    parameters['capture-logits-output'] = 'hidden'
    with pytest.raises(ValueError, match='capture-logits-output'):
        module.load_deployment(write_config(root, config))


def test_capture_request_bound_requires_complete_kv_mode(ops, deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    config['actors'][-1].setdefault('parameters', {})['capture-max-request-bytes'] = 1 << 20
    with pytest.raises(ValueError, match='capture-max-request-bytes'):
        module.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize('names', [
    'logits,epoch.h',
    ','.join('output-' + str(index) for index in range(65)),
    'logits,logits',
    'logits,,epoch.h',
])
def test_capture_output_name_list_is_bounded_and_unique(ops, deployment, names):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    parameters = config['actors'][-1].setdefault('parameters', {})
    parameters['capture-complete-kv-state'] = True
    parameters['capture-logits-output'] = names
    expect_error = (names.count(',') + 1 > 64 or ',,' in names or
                    'logits,logits' == names)
    if expect_error:
        with pytest.raises(ValueError, match='capture-logits-output'):
            module.load_deployment(write_config(root, config))
        assert not (root / 'state_root').exists()
    else:
        module.load_deployment(write_config(root, config))


def test_cli_prepare_intent_precedes_inference_validation(ops, deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = _stored_deployment(deployment, prepare=True)
    config.pop('operation')
    config['requester']['turns'] = [{'input_file': 'absent-input', 'options_file': 'absent-options'}]
    config['model'] = dict(plan='absent-plan', manifest='absent-manifest', tokenizer='absent-tokenizer')
    path = write_config(root, config)
    frozen = module.load_deployment(path, prepare_only=True)
    assert frozen['operation'] == 'prepare' and frozen['model'] == {}
    assert 'turns' not in frozen['requester']
    assert config.get('operation') is None  # Input configuration is not mutated.


def test_owned_repo_node_is_independent_of_external_requester(ops, deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = _stored_deployment(deployment, prepare=False)
    for actor in config['actors']:
        if actor['kind'] not in ('controller', 'repo'):
            for key in ('node', 'credential_home', 'resources', 'parameters'):
                actor.pop(key, None)
            actor['external'] = True
    config['requester'] = {}
    config['artifact_authority'] = {}
    repo = next(actor for actor in config['actors'] if actor['kind'] == 'repo')
    repo['parameters'] = {'repo-node': '/test/persistent-node', 'request-timeout-ms': 30000}
    frozen = module.load_deployment(write_config(root, config))
    actor = next(actor for actor in frozen['actors'] if actor['kind'] == 'repo')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    argv, _ = cluster._native_launch(frozen, actor, root, state)
    assert argv[argv.index('--repo-node') + 1] == '/test/persistent-node'
    assert argv[argv.index('--provider-identity') + 1] == '/test/repo-provider'
    assert argv[argv.index('--request-timeout-ms') + 1] == '30000'


@pytest.mark.parametrize('node', ['/test/repo-node', '/different', '/', 4])
def test_owned_repo_node_must_match_requester_target(ops, deployment, node):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = _stored_deployment(deployment, prepare=True)
    repo = next(actor for actor in config['actors'] if actor['kind'] == 'repo')
    repo['parameters'] = {'repo-node': node}
    if node == '/test/repo-node':
        module.load_deployment(write_config(root, config))
    else:
        with pytest.raises(ValueError, match='repo_node|repo-node'):
            module.load_deployment(write_config(root, config))
        assert not (root / 'state_root').exists()


@pytest.mark.parametrize('kind', [[], {}, None, 0])
def test_prepare_raw_actor_kind_uses_configuration_error(ops, deployment, kind):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = deployment
    config['actors'][0]['kind'] = kind
    with pytest.raises(module.DeploymentConfigError, match='actor.kind'):
        module.load_deployment(write_config(root, config), prepare_only=True)
    assert not (root / 'evidence_root').exists()


def test_stored_consumer_handle_is_input_and_repo_identity_is_preserved(ops, deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = _stored_deployment(deployment, prepare=False)
    frozen = module.load_deployment(write_config(root, config))
    value = frozen['requester']['model_input']
    assert value['private_handle_file'] == str(root / 'private-model' / 'handle.json')
    assert value['repo_target']['repo_node'] == '/test/repo-node'
    assert 'file' not in frozen['requester']['catalog']['source']
    (root / 'private-model' / 'handle.json').unlink()
    with pytest.raises(module.DeploymentConfigError, match='required input is unavailable'):
        module.load_deployment(write_config(root, config))


@pytest.mark.parametrize('case,expected', [
    ('run-publish', 'requires prepare'), ('prepare-stored', 'cannot prepare'),
    ('mixed', 'cannot combine'), ('source-file', 'cannot read source'),
    ('symlink', 'must not use symlinks'), ('foreign-repo', 'declared Repo provider')])
def test_stored_modes_reject_inconsistent_projection(ops, deployment, case, expected):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root, config = _stored_deployment(deployment, prepare=False)
    if case == 'run-publish':
        config['requester']['model_input']['mode'] = 'publish-stored'
    elif case == 'prepare-stored':
        config = module.preparation_deployment(config)
    elif case == 'mixed':
        config['requester']['encrypted_repository'] = {'path': 'alternate-store'}
    elif case == 'source-file':
        config['requester']['catalog']['source']['file'] = 'plan.json'
    elif case == 'symlink':
        path = root / 'private-model' / 'handle.json'
        path.rename(path.with_suffix('.original'))
        path.symlink_to(path.with_suffix('.original'))
    elif case == 'foreign-repo':
        config['requester']['model_input']['repo_target']['provider_identity'] = '/other/repo'
    with pytest.raises(module.DeploymentConfigError, match=expected):
        module.load_deployment(write_config(root, config))
    assert not (root / 'evidence_root').exists()


def test_prepare_projection_drops_scheduler_gpu_reservation(ops):
    module = importlib.import_module('_spec217_ops.deployment_config')
    config = {'actors': [], 'nodes': [{'gpu_devices': ['0', '1']}],
              'platform': {'kind': 'slurm-apptainer', 'slurm': {'gpu': {'count': 2}}},
              'requester': {}}
    prepared = module.preparation_deployment(config)
    assert prepared['platform']['slurm']['gpu']['count'] == 0
    assert config['platform']['slurm']['gpu']['count'] == 2


@pytest.mark.parametrize('status,failure,expected', [
    ('STOPPED', 'PREPARATION_TIMEOUT', 1), ('STOPPED', None, 1),
    ('COMPLETE', None, 1), ('PREPARED', None, 0), ('PREPARED', 'EDQUOT', 1)])
def test_prepare_cli_failure_is_not_successful_cleanup(ops, deployment, monkeypatch,
                                                       status, failure, expected):
    cli = importlib.import_module('_spec217_ops.cli')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = deployment
    path = write_config(root, config)
    received = []
    def run(action, *args, **kwargs):
        received.append(action)
        return {'status': status, 'failure': failure}
    monkeypatch.setattr(cluster, 'run_cluster', run)
    assert cli.main(['cluster', 'prepare', '--config', str(path)]) == expected
    assert received == ['prepare']


def trust_resource_bytes(schema, extra=()):
    rows = [(b'R', str(schema)), *extra]
    return b'NDNSF_TRUST_RESOURCES_V1\0' + b''.join(
        flag + b'\0' + path.encode() + b'\0' for flag, path in rows)


@pytest.mark.parametrize('change', ['valid', 'version', 'truncated', 'flag', 'duplicate',
                                  'retired-sidecar', 'extra-optional', 'trailing',
                                  'bytes', 'records', 'relative'])
def test_native_trust_resource_record_boundary(ops, tmp_path, change):
    module = importlib.import_module('_spec217_ops.trust_resources')
    schema = tmp_path / 'schema with spaces.conf'
    raw = trust_resource_bytes(schema)
    if change == 'version':
        raw = raw.replace(b'V1', b'V2')
    elif change == 'truncated':
        raw = raw[:-1]
    elif change == 'flag':
        raw = raw.replace(b'\0R\0', b'\0X\0')
    elif change == 'duplicate':
        raw = trust_resource_bytes(schema, [(b'R', str(schema))])
    elif change == 'retired-sidecar':
        raw = trust_resource_bytes(schema, [(b'O', str(schema) + '.producer-signers')])
    elif change == 'extra-optional':
        raw = trust_resource_bytes(schema, [(b'O', str(tmp_path / 'other'))])
    elif change == 'trailing':
        raw += b'diagnostic'
    elif change == 'bytes':
        raw = b'x' * (module.MAX_BYTES + 1)
    elif change == 'records':
        raw = trust_resource_bytes(schema, [(b'R', str(tmp_path / str(i)))
                                            for i in range(module.MAX_RECORDS)])
    elif change == 'relative':
        raw = trust_resource_bytes(schema, [(b'R', 'relative.cert')])
    if change == 'valid':
        assert module.decode_resources(raw, schema) == {
            str(schema): True}
    else:
        with pytest.raises(module.TrustResourceError):
            module.decode_resources(raw, schema)


@pytest.mark.parametrize('change', ['valid', 'diagnostic', 'overflow', 'timeout'])
def test_trust_probe_separates_streams_and_reaps_actual_child(ops, tmp_path, change):
    module = importlib.import_module('_spec217_ops.trust_resources')
    schema = tmp_path / 'schema.conf'
    raw = trust_resource_bytes(schema)
    program = 'import sys,time; sys.stdout.buffer.write(bytes.fromhex(' + repr(raw.hex()) + '))'
    if change == 'diagnostic':
        program += '; sys.stderr.write("unexpected diagnostic")'
    elif change == 'overflow':
        program += '; sys.stdout.buffer.write(b"x" * 1048577)'
    elif change == 'timeout':
        program += '; sys.stdout.flush(); time.sleep(30)'
    command = [sys.executable, '-c', program]
    if change == 'valid':
        records, proof = module.inspect_resources(command, schema, dict(os.environ), 2)
        assert records[str(schema)] is True
        assert proof['stderr_base64'] == ''
    else:
        with pytest.raises(module.TrustResourceError) as caught:
            module.inspect_resources(command, schema, dict(os.environ), .1 if change == 'timeout' else 2)
        proof = caught.value.proof
        assert proof is not None
    assert len(proof['cleanup']) == 1
    child = proof['cleanup'][0]
    assert child['reaped'] and not child['forced'] and child['error'] is None
    with pytest.raises(ProcessLookupError):
        os.kill(child['pid'], 0)


@pytest.mark.parametrize('change', ['valid', 'missing', 'anchor-output', 'other-provider-output',
                                  'storage', 'credential', 'unreadable', 'symlink'])
def test_trust_resources_protect_all_outputs_and_absent_candidates(ops, deployment, change):
    parser, _ = ops
    module = importlib.import_module('_spec217_ops.trust_resources')
    root, raw = deployment
    config = parser.load_deployment(write_config(root, raw))
    schema = Path(config['security']['trust_schema'])
    anchor = root / 'public-anchor.cert'
    anchor.write_bytes(b'path-admission fixture; native certificate validation is separate')
    records = {str(schema): True, str(anchor): True}
    if change == 'missing':
        anchor.unlink()
    elif change == 'anchor-output':
        config['requester']['turns'][0]['output_file'] = str(anchor)
    elif change == 'other-provider-output':
        next(a for a in config['actors'] if a['id'] == 'p1')['parameters']['statistics-file'] = str(anchor)
    elif change == 'storage':
        config['storage']['cache_root'] = str(root)
    elif change == 'credential':
        config['actors'][0]['credential_home'] = str(root)
    elif change == 'unreadable':
        if os.geteuid() == 0:
            pytest.skip('root bypasses ordinary read permissions')
        anchor.chmod(0)
    elif change == 'symlink':
        anchor.unlink()
        anchor.symlink_to(schema)
    before = copy.deepcopy(config)
    try:
        if change == 'valid':
            assert module.admit_resources(config, records) == [schema, anchor]
        else:
            with pytest.raises(RuntimeError):
                module.admit_resources(config, records)
        assert config == before
        assert anchor.exists() == (change != 'missing')
    finally:
        if change == 'unreadable':
            anchor.chmod(0o600)


@pytest.mark.parametrize('change', ['valid', 'requester-output', 'provider-output', 'missing'])
def test_host_trust_admission_precedes_generated_files(ops, deployment, monkeypatch, change):
    parser, _ = ops
    root, raw = deployment
    schema = root / 'trust.conf'
    anchor = root / 'anchor.cert'
    anchor.write_bytes(b'input preserved')
    if change == 'requester-output':
        raw['requester']['turns'][0]['output_file'] = str(anchor)
    elif change == 'provider-output':
        raw['actors'][-1]['parameters'] = {'statistics-file': str(anchor)}
    elif change == 'missing':
        anchor.unlink()
    source = write_config(root, raw)
    cluster = importlib.import_module('_spec217_ops.cluster')
    resources = importlib.import_module('_spec217_ops.trust_resources')
    operation = root / 'state_root' / raw['deployment_id']
    inspected = []

    def native_boundary(command, selected_schema, env, timeout):
        assert command[-2:] == ['--trust-resources', str(schema)]
        assert selected_schema == str(schema) and timeout == 2
        assert not (operation / 'state.json').exists()
        inspected.append(command)
        return {str(schema): True, str(anchor): True}, {}

    def stop_before_roles(_):
        assert change == 'valid'
        raise RuntimeError('CONTROLLED_HOST_PREFLIGHT_STOP')

    def forbidden(*args, **kwargs):
        raise AssertionError('generated role inputs must follow trust-resource admission')

    monkeypatch.setattr(resources, 'inspect_resources', native_boundary)
    monkeypatch.setattr(cluster, '_host_preflight', stop_before_roles)
    monkeypatch.setattr(cluster, '_native_launch', forbidden)
    with pytest.raises(RuntimeError, match='CONTROLLED_HOST_PREFLIGHT_STOP' if change == 'valid'
                       else 'TRUST_RESOURCE_'):
        cluster._up(source, operation, 2)
    assert len(inspected) == 1 and anchor.exists() == (change != 'missing')
    assert schema.read_bytes() == b'configuration path fixture\n'


@pytest.mark.parametrize('change', ['framing', 'timeout', 'admission', 'cancel'])
def test_host_cli_preserves_failed_native_probe_evidence(ops, deployment, capsys, monkeypatch, change):
    _, cli = ops
    root, config = deployment
    schema = root / 'trust.conf'
    anchor = root / 'trusted.crt'
    anchor.write_bytes(b'anchor')
    if change == 'admission':
        config['requester']['turns'][0]['output_file'] = str(anchor)
    payload = b'broken' if change == 'framing' else trust_resource_bytes(schema, [(b'R', str(anchor))])
    program = '#!' + sys.executable + '\nimport sys,time\n'
    program += ('time.sleep(30)\n' if change in ('timeout', 'cancel') else
                'sys.stdout.buffer.write(bytes.fromhex(' + repr(payload.hex()) + '))\n')
    executable = root / 'release/bin/ndnsf-identity-check'
    executable.write_text(program)
    ledger = root / 'installed.json'
    rows = json.loads(ledger.read_text())
    rows['files'][str(executable)]['installed']['sha256'] = hashlib.sha256(
        executable.read_bytes()).hexdigest()
    ledger.write_text(json.dumps(rows))
    if change == 'cancel':
        processes = importlib.import_module('_spec217_ops.processes')
        launch = processes.subprocess.Popen

        def cancel_after_owned_launch(*args, **kwargs):
            child = launch(*args, **kwargs)
            wait = child.wait
            cancelled = False

            def interrupted_wait(*args, **kwargs):
                nonlocal cancelled
                if not cancelled:
                    cancelled = True
                    raise KeyboardInterrupt('controlled cancellation after actual child launch')
                return wait(*args, **kwargs)

            child.wait = interrupted_wait
            return child

        monkeypatch.setattr(processes.subprocess, 'Popen', cancel_after_owned_launch)
    with pytest.raises(SystemExit) as caught:
        cli.main(['cluster', 'up', '--config', str(write_config(root, config)), '--timeout', '2'])
    assert caught.value.code == (130 if change == 'cancel' else 2)
    errors = capsys.readouterr().err
    line = next(item for item in errors.splitlines() if item.startswith('NDNSF_TRUST_RESOURCE_FAILURE='))
    proof = json.loads(line.split('=', 1)[1])
    assert proof['command'][-2:] == ['--trust-resources', str(schema)]
    assert proof['wall_seconds'] > 0 and len(proof['cleanup']) == 1
    assert proof['cleanup'][0]['reaped'] and not proof['cleanup'][0]['forced']
    assert 'stdout_base64' in proof and 'stderr_base64' in proof
    assert anchor.read_bytes() == b'anchor'
    assert schema.read_bytes() == b'configuration path fixture\n'


@pytest.fixture
def minindn_deployment(deployment):
    base, config = deployment
    topology = base / 'topology.conf'
    topology.write_text('[nodes]\na: _\nb: _\n[links]\na:b delay=5ms\n')
    config['platform'] = dict(kind='minindn', topology=str(topology),
                              topology_sha256='sha256:' + hashlib.sha256(topology.read_bytes()).hexdigest())
    first = config['nodes'][0]
    first.update(id='a', host='a')
    second = copy.deepcopy(first)
    second.update(id='b', host='b')
    second['nfd']['socket'] = 'b.sock'
    config['nodes'].append(second)
    for actor in config['actors']:
        actor['node'] = 'b' if actor['id'] == 'p1' else 'a'
    return base, config


def test_minindn_shared_model_keeps_writable_provider_caches_private(ops, minindn_deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = minindn_deployment
    source = root / 'shared'
    source.mkdir()
    (source / 'source.json').write_text('{}')
    providers = [a for a in config['actors'] if a['kind'] == 'provider']
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({a['identity']: 'key.pem' for a in providers}))
    for actor, visible in zip(providers, [[], 'all']):
        view = root / (actor['id'] + '.json')
        view.write_text(json.dumps(dict(mode='shared_verified', root=str(source), visible=visible)))
        actor['parameters'] = {'experiment-shared-model': str(view), 'selection-provisioned': True,
                               'selection-offer-key-file': 'key.pem',
                               'grant-authority-public-key': 'key.pem',
                               'recipient-key-map': 'recipients.json'}
    frozen = module.load_deployment(write_config(root, config))
    caches = []
    for actor in [a for a in frozen['actors'] if a['kind'] == 'provider']:
        argv, _ = cluster._native_launch(frozen, actor, root,
                                         dict(boot_id='a' * 32, configuration_sha256='b' * 64))
        assert argv[argv.index('--experiment-shared-model') + 1] == str(root / (actor['id'] + '.json'))
        caches.append(argv[argv.index('--artifact-cache-dir') + 1])
    assert len(set(caches)) == 2
    providers[0]['parameters']['cache-compatibility-source-dir'] = str(source)
    with pytest.raises(ValueError, match='experiment-shared-model'):
        module.load_deployment(write_config(root, config))
    del providers[0]['parameters']['cache-compatibility-source-dir']
    (source / 'source.json').unlink()
    with pytest.raises(ValueError, match='experiment-shared-model'):
        module.load_deployment(write_config(root, config))


@pytest.mark.parametrize('option', [{}, {'enable-segment-manifest': True},
                                    {'enable-segment-manifest': False},
                                    {'enable-segment-manifest': 'true'}])
def test_wan_warm_preparation_pins_signed_segment_manifests(tmp_path, option):
    (tmp_path / 'workload').mkdir()
    (tmp_path / 'workload/fixture.json').write_text('{}')
    clip = tmp_path / 'clip'
    clip.mkdir()
    (clip / 'manifest.json').write_text('{}')
    config = {
        'actors': [{'kind': 'provider', 'parameters': option},
                   {'kind': 'provider', 'parameters': {'tensor-segment-bytes': 7600}}],
        'requester': {'model_input': {'mode': 'source-cache'},
                      'wan_generation': {'output_directory': str(clip)}},
    }
    cold = tmp_path / 'deployment.json'
    cold.write_text(json.dumps(config))
    prepare_warm = runpy.run_path(str(ROOT / 'tests/minindn/prepare-wan-video-run.py'))[
        'prepare_warm']
    if option.get('enable-segment-manifest', True) is not True:
        with pytest.raises(ValueError, match='requires .* signed segment manifests'):
            prepare_warm(cold)
        assert not (tmp_path / 'deployment-warm.json').exists()
    else:
        warm = json.loads(prepare_warm(cold).read_text())
        assert all(actor['parameters']['enable-segment-manifest'] is True
                   for actor in warm['actors'])
        assert warm['actors'][1]['parameters']['tensor-segment-bytes'] == 7600
    assert json.loads(cold.read_text()) == config


@pytest.mark.parametrize('change, message', [
    ('normal', ''),
    ('local-cache', ''),
    ('local-cache-repo-component', 'local Wan cache requires a source-only component'),
    ('trace', ''),
    ('trace-limit', ''),
    ('trace-limit-disabled', 'requires test_wan_fixture_trace=true'),
    ('trace-limit-zero', 'expected integer'),
    ('trace-limit-bool', 'expected integer'),
    ('trace-limit-excess', 'exceeds native trace byte limit'),
    ('trace-not-opted-in', 'requires Wan generation on MiniNDN or Slurm and test_only=true'),
    ('trace-wrong-type', 'expected boolean'),
    ('manifest-disabled', 'Wan generation requires signed segment manifests'),
    ('manifest-enabled', ''),
    ('mixed', 'without turns'),
    ('same-model', 'distinct DiT and VAE'),
    ('tokenizer-output', 'output overlaps protected input'),
    ('shared-handle', 'component private files must be distinct'),
    ('component-output', 'overlaps Wan clip output directory'),
    ('missing-weight', 'required input is unavailable'),
])
def test_minindn_launches_wan_requester_with_isolated_component_paths(
        ops, minindn_deployment, change, message):
    parser, _ = ops
    root, config = minindn_deployment
    requester = config['requester']
    turns = requester.pop('turns')
    requester['fixed_placement'] = {'role_providers': {'rank0': '/test/p0', 'rank1': '/test/p1'}}
    models = root / 'components'
    models.mkdir(mode=0o700)
    tokenizer_dir = root / 'text'
    tokenizer_dir.mkdir(mode=0o700)
    (tokenizer_dir / 'tokenizer.json').write_text('{}')
    wan = requester['wan_generation'] = {
        'denoiser_config_file': 'components/dit.json',
        'decoder_config_file': 'components/vae.json',
        'output_directory': 'clips/clip-1',
        'tokenizer': {'file': 'text/tokenizer.json', 'digest': 'sha256:' + 'a' * 64, 'slots': 3},
        'positive_prompt': 'lake',
        'negative_prompt': '',
    }
    if change in ('manifest-disabled', 'manifest-enabled'):
        provider = next(actor for actor in config['actors'] if actor['kind'] == 'provider')
        provider.setdefault('parameters', {})['enable-segment-manifest'] = (
            change == 'manifest-enabled')
    providers = [actor for actor in config['actors'] if actor['kind'] == 'provider']
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps(
        {actor['identity']: 'key.pem' for actor in providers}))
    for provider in providers:
        provider.setdefault('parameters', {}).update({
            'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'})
    if change in ('trace', 'trace-not-opted-in', 'trace-wrong-type') or change.startswith('trace-limit'):
        requester['test_wan_fixture_trace'] = 'true' if change == 'trace-wrong-type' else True
        if change == 'trace' or change.startswith('trace-limit'):
            requester['test_only'] = True
    if change.startswith('trace-limit'):
        requester['test_wan_fixture_trace_max_bytes'] = 2 << 30
        if change == 'trace-limit-disabled':
            requester['test_wan_fixture_trace'] = False
        elif change == 'trace-limit-zero':
            requester['test_wan_fixture_trace_max_bytes'] = 0
        elif change == 'trace-limit-bool':
            requester['test_wan_fixture_trace_max_bytes'] = True
        elif change == 'trace-limit-excess':
            requester['test_wan_fixture_trace_max_bytes'] += 1
    if change == 'mixed':
        requester['turns'] = turns
    if change == 'same-model':
        wan['decoder_config_file'] = wan['denoiser_config_file']
    if change == 'tokenizer-output':
        wan['output_directory'] = 'text'
    local = change.startswith('local-cache')
    if local:
        cache = root / 'local-models'
        cache.mkdir()
        (cache / 'cache-identity.json').write_text('{}')
        requester['model_input'] = {'mode': 'source-cache', 'source_directory': str(cache),
                                    'source_namespace': 'sha256:' + 'a' * 64}
        config['actors'] = [actor for actor in config['actors'] if actor['kind'] != 'repo']
    for key in ('dit', 'vae'):
        model = {
            'schema': 'ndnsf-di-native-requester-v1',
            'core': {'trust_schema_file': '../trust.conf'},
            'grant': {'requester_private_key_file': '../key.pem'},
            'catalog': {'source': {'file': '../plan.json'}},
            'model_input': {
                'mode': 'source', 'preparation_state_file': f'private/{key}-prep.json',
                'private_handle_file': f'private/{key}-handle.json',
            },
        }
        if key == 'vae' and change == 'shared-handle':
            model['model_input']['private_handle_file'] = 'private/dit-handle.json'
        if key == 'vae' and change == 'component-output':
            model['model_input']['private_handle_file'] = '../clips/clip-1/vae-handle.json'
        if key == 'vae' and change == 'missing-weight':
            model['catalog']['source']['initializer_file'] = '../missing-weight.bin'
        if local and (change == 'local-cache' or key == 'dit'):
            model['model_input'] = {'mode': 'source'}
            model['catalog']['source'] = {}
        (models / (key + '.json')).write_text(json.dumps(model))
    deployment = write_config(root, config)
    if message:
        with pytest.raises(parser.DeploymentConfigError, match=message):
            parser.load_deployment(deployment)
        return
    frozen = parser.load_deployment(deployment)
    assert not (root / 'clips').exists()
    assert not (models / 'private').exists()
    assert all(actor['parameters']['enable-segment-manifest'] is True
               for actor in frozen['actors'] if actor['kind'] == 'provider')
    cluster = importlib.import_module('_spec217_ops.cluster')
    state = {'boot_id': 'wan-test', 'configuration_sha256': 'b' * 64}
    for provider in (actor for actor in frozen['actors'] if actor['kind'] == 'provider'):
        argv, _ = cluster._native_launch(frozen, provider, root, state)
        assert argv.count('--enable-segment-manifest') == 1
        assert '--disable-segment-manifest' not in argv
    actor = next(a for a in frozen['actors'] if a['kind'] == 'requester')
    argv, _ = cluster._native_launch(frozen, actor, root, state)
    assert argv == [str(root / 'release/bin/DI_NativeRequester'), '--config',
                    str(root / 'requester.json')]
    native = json.loads((root / 'requester.json').read_text())
    assert 'turns' not in native
    assert native.get('test_wan_fixture_trace', False) is (change in ('trace', 'trace-limit'))
    if change == 'trace-limit':
        assert native['test_wan_fixture_trace_max_bytes'] == 2 << 30
    assert native['wan_generation']['denoiser_config_file'] == str(models / 'dit.json')
    assert native['wan_generation']['decoder_config_file'] == str(models / 'vae.json')
    assert native['wan_generation']['tokenizer']['file'] == str(tokenizer_dir / 'tokenizer.json')
    assert native['wan_generation']['output_directory'] == str(root / 'clips/clip-1')
    assert (root / 'clips').is_dir()
    assert not (root / 'clips/clip-1').exists()
    if local:
        assert 'model_input' not in native
        assert native['cache_compatibility']['source_directory'] == str(cache)
        assert not (models / 'private').exists()
        assert all(actor['parameters']['cache-compatibility-source-dir'] == str(cache)
                   for actor in frozen['actors'] if actor['kind'] == 'provider')
    else:
        assert (models / 'private').stat().st_mode & 0o777 == 0o700


@pytest.mark.parametrize('departure', [False, True])
def test_native_qualification_barriers_require_explicit_minindn_mode(ops, minindn_deployment, departure):
    parser, _ = ops
    root, config = minindn_deployment
    requester = config['requester']
    requester['test_only'] = True
    requester['kv_handoff'] = {'wait_for_departure': departure}
    requester['test_stream_barrier'] = dict(ready_file='cold-ready', release_file='cold-release',
                                             timeout_ms=30000)
    requester['test_handoff_barrier'] = dict(ready_file='handoff-ready', release_file='handoff-release',
                                              timeout_ms=650000 if departure else 60000)
    resolved = parser.load_deployment(write_config(root, config))
    assert resolved['requester']['test_stream_barrier']['ready_file'] == str(root / 'cold-ready')
    assert not (root / 'cold-ready').exists()
    # Call the same translator gate without requiring an unrelated host topology change.
    with pytest.raises(parser.DeploymentConfigError, match='MiniNDN test_only'):
        parser._translate_requester(requester, {}, {}, '', '', '', lambda *a, **k: None,
                                    lambda *a, **k: None, allow_test_barriers=False)


@pytest.mark.parametrize('change,message', [
    (lambda c: c['requester'].pop('test_only'), 'MiniNDN test_only'),
    (lambda c: c['requester'].update(test_only=1), 'MiniNDN test_only'),
    (lambda c: c['requester']['test_stream_barrier'].update(timeout_ms=True), 'expected integer'),
    (lambda c: c['requester']['test_stream_barrier'].update(timeout_ms=0), 'expected integer'),
    (lambda c: c['requester']['test_stream_barrier'].update(timeout_ms=60001), 'native barrier limit'),
    (lambda c: c['requester']['test_stream_barrier'].update(extra='unused'), 'unknown fields'),
    (lambda c: c['requester']['test_stream_barrier'].pop('release_file'), 'missing fields'),
    (lambda c: c['requester']['test_stream_barrier'].update(ready_file=''), 'nonempty text'),
    (lambda c: c['requester']['test_stream_barrier'].update(release_file='cold-ready'), 'distinct'),
    (lambda c: c['requester']['test_stream_barrier'].update(ready_file='key.pem'), 'protected input'),
    (lambda c: c['requester']['test_stream_barrier'].update(
        ready_file=c['requester']['turns'][0]['output_file']), 'another output'),
])
def test_native_qualification_barriers_reject_unsafe_inputs(ops, minindn_deployment, change, message):
    parser, _ = ops
    root, config = minindn_deployment
    config['requester'].update(test_only=True, test_stream_barrier={
        'ready_file': 'cold-ready', 'release_file': 'cold-release', 'timeout_ms': 30000})
    change(config)
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))


def training_forwarding_case(sites, fedavg=False):
    """Build independent RIB/FIB, face and interface receipts for the five leaves."""
    checker = runpy.run_path(str(ROOT / 'Experiments/check-minindn-star.py'))
    providers = [f'provider{i}' for i in range(4)]
    leaves = ['requester', *providers]
    routers = ['router', 'router2'] if sites else ['router']
    links = {name: [] for name in leaves + routers}
    edges = [(leaf, 'router2' if sites and leaf in providers[2:] else 'router')
             for leaf in leaves]
    if sites:
        edges.append(('router', 'router2'))
    for i, (left, right) in enumerate(edges, 1):
        slow = sites == 'constrained' and left == 'router'
        for src, dst, side in ((left, right, 1), (right, left, 2)):
            links[src].append(dict(
                peer=dst, interface=f'{src}-{dst}', ip=f'10.0.{i}.{side}', peer_ip=f'10.0.{i}.{3-side}',
                rxBytes=0, txBytes=0, delay='2ms' if slow else '0.05ms', bw=100 if slow else 1000,
                qdisc='netem delay 1.999ms' if slow else 'netem delay 49us',
                **{'class': 'htb rate 100Mbit' if slow else 'htb rate 1Gbit'}))
    identities = dict(controller='/c', authority='/a', requester='/requester',
                      providers=['/' + n for n in providers], group='/g')
    actors = [dict(role=i, node=n, identity='/' + n, pid=100 + i) for i, n in enumerate(providers)]
    record = dict(schema='ndnsf-di-installed-training-minindn-v1', dataset='qwen', providers=4,
                  mode='sync-dp', placement='fixed', scenario='normal', verify_repeat=1,
                  topology_nodes=list(links), identities=identities, phases=dict(providers=actors))
    if fedavg:
        record.update(mode='fedavg', optimizer='sgd', steps=0, rounds=4, local_steps=8)
    origins = {'/c': ['router'], '/a': ['router'], **{'/' + n: [n] for n in leaves}}
    origins.update({prefix + '/KEY': owners for prefix, owners in origins.items()})
    origins['/g'] = leaves
    strategies = ['prefix=/g/v=3 strategy=/localhost/nfd/strategy/multicast/v=1']
    strategies += [f'prefix={prefix} strategy=/localhost/nfd/strategy/best-route/v=5'
                   for prefix in origins]
    before = {}
    for i, (node, adj) in enumerate(links.items(), 1):
        sock = f'/run/nfd/{node}.sock'
        peers = {link['peer']: j for j, link in enumerate(adj, 1)}
        faces = [f'faceid=99 remote=fd://4 local=unix://{sock} ']
        for link in adj:
            faces.append(f"faceid={peers[link['peer']]} remote=udp4://{link['peer_ip']}:6363 "
                         f"local=udp4://{link['ip']}:6363 in={{0i 0d 0n 0B}} out={{0i 0d 0n 0B}}")
        rib, fib = [], []
        for prefix, owners in origins.items():
            hops = set()
            for owner in set(owners) - {node}:
                if node in leaves:
                    hops.add(1)
                elif owner in peers:
                    hops.add(peers[owner])
                else:
                    hops.add(peers['router2' if node == 'router' else 'router'])
            rib.extend(f'prefix={prefix} nexthop={h}' for h in hops)
            fib.append(prefix + ' nexthops={' + ' '.join(f'faceid={h}' for h in hops) + '}')
        before[node] = dict(host=node, socket=sock, pid=i, netns=f'net:[{i}]', status='running',
                            links=adj, face='\n'.join(faces), route='\n'.join(rib),
                            fib='\n'.join(fib), strategy='\n'.join(strategies))
    after = copy.deepcopy(before)
    for row in after.values():
        row['face'] = row['face'].replace('0i 0d 0n 0B', '1i 2d 0n 300B')
        for link in row['links']:
            link.update(rxBytes=1000, txBytes=1000)
    if sites:
        path = ROOT / 'Experiments/Topology' / f'qwen-cpu-sites-{sites}.conf'
        record.update(sites=sites, topology_sha256='sha256:' + hashlib.sha256(path.read_bytes()).hexdigest())
        pids = {'nfd/' + n: dict(pid=row['pid']) for n, row in before.items()}
        pids.update({p['node']: dict(pid=p['pid']) for p in actors})
        counters = {link['interface'] + '/' + k: 0 for n in routers for link in links[n]
                    for k in ('rx', 'tx')}
        empty = {edge: dict(txBytes=0, rxBytes=0) for edge in ('router/router2', 'router2/router')}
        evaluate = dict(routerBytes=counters.copy(), siteBytes=empty, actors=pids)
        counters.update({'router-router2/tx': 501, 'router2-router/rx': 500,
                         'router2-router/tx': 403, 'router-router2/rx': 400})
        measured = {'router/router2': dict(txBytes=501, rxBytes=500),
                    'router2/router': dict(txBytes=403, rxBytes=400)}
        record['phases']['rounds'] = [dict(round=1, routerBytes=counters, siteBytes=measured,
                                           actors=pids, evaluate=evaluate)]
    return checker, record, before, after


@pytest.mark.parametrize('sites,fedavg', [
    (None, False), ('fast', False), ('constrained', False), ('fast', True), ('constrained', True)])
def test_training_forwarding_verifies_each_tree_edge(sites, fedavg):
    checker, record, before, after = training_forwarding_case(sites, fedavg)
    delta = checker['check'](checker['training_config'](record), before, after)
    assert len(delta) == (12 if sites else 10)
    edge = 'router2/provider3' if sites else 'router/provider3'
    assert delta[edge]['txBytes'] == 1000 and delta[edge]['outData'] == 2


def test_two_site_fedavg_requires_fixed_qwen_and_one_pass():
    checker, record, _, _ = training_forwarding_case('fast', fedavg=True)
    checker['training_config'](dict(record, optimizer='local-adamw', adam_epsilon=1e-4))
    ids = record['identities']
    for change in (dict(mode='other'), dict(dataset='synthetic'), dict(placement='dynamic'),
                   dict(providers=2, identities=dict(ids, providers=ids['providers'][:2]))):
        with pytest.raises(ValueError, match='four fixed Qwen'):
            checker['training_config'](dict(record, **change))
    for change in (dict(optimizer='adamw'), dict(steps=32), dict(steps=False), dict(rounds=3),
                   dict(rounds=4.0), dict(local_steps=8.0), dict(rounds=True, local_steps=32),
                   dict(rounds=32, local_steps=True), dict(rounds=-4, local_steps=-8)):
        with pytest.raises(ValueError, match='invalid two-site FedAvg schedule'):
            checker['training_config'](dict(record, **change))


@pytest.mark.parametrize('fedavg', [False, True])
@pytest.mark.parametrize('change,message', [
    (lambda s, r: s['provider2']['links'][0].update(peer='router'), 'bypass|asymmetric'),
    (lambda s, r: s['router2'].update(face=s['router2']['face'].replace(
        'local=udp4://10.0.6.2', 'local=udp4://10.0.4.2')), 'wrong local face'),
    (lambda s, r: s['router'].update(route=s['router']['route'].replace(
        'prefix=/provider3 nexthop=4', 'prefix=/provider3 nexthop=2')), 'next hop'),
    (lambda s, r: s['router2'].update(fib=s['router2']['fib'].replace(
        '/g nexthops=', '/missing nexthops=')), 'next hop'),
    (lambda s, r: s['router2']['links'][-1].update(qdisc='netem delay 49us'), 'link parameters'),
    (lambda s, r: s['router']['links'][-1].update({'class': 'htb rate 1Gbit'}), 'link parameters'),
    (lambda s, r: s['provider1']['links'][0].pop('txBytes'), 'missing training link'),
    (lambda s, r: r['providers'][2].update(role=1), 'Provider assignment'),
    (lambda s, r: r['rounds'][0].pop('siteBytes'), 'site byte direction'),
    (lambda s, r: r['rounds'][0]['routerBytes'].pop('router2-router/tx'), 'interface cover'),
    (lambda s, r: r['rounds'][0]['routerBytes'].update({'router-router2/rx': 0}),
     'missing site traffic'),
    (lambda s, r: r['rounds'][0]['siteBytes']['router/router2'].update(rxBytes=400),
     'site byte direction'),
    (lambda s, r: r['rounds'][0]['evaluate']['routerBytes'].update({'router-router2/tx': 500}),
     'interface byte window'),
])
def test_two_site_training_rejects_wrong_or_missing_evidence(change, message, fedavg):
    checker, record, before, after = training_forwarding_case('constrained', fedavg)
    config = checker['training_config'](record)
    change(after, record['phases'])
    with pytest.raises(ValueError, match=message):
        checker['check'](config, before, after)


@pytest.mark.parametrize('late,refetch,shared', [('3', False, True), ('2', False, False),
                                                ('3', True, False)])
def test_tensor_cs_trace_requires_another_consumer_without_refetch(tmp_path, monkeypatch,
                                                                  late, refetch, shared):
    verify = runpy.run_path(str(ROOT / 'Experiments/check-minindn-star.py'))['verify_tensor']
    actors = [dict(kind='provider', identity='/p' + i, node='p' + i) for i in '123']
    faces = {('router', 'p' + i): (i, []) for i in '123'}
    monkeypatch.setitem(verify.__globals__, 'check_snapshot', lambda *_: faces)
    name = '/p1/NDNSF-DI/tensor/op/TENSOR_PARTIAL/DATA/seg=0'
    trace = [f'onIncomingInterest in=2 interest={name}', f'onContentStoreMiss interest={name}',
             f'onOutgoingInterest out=1 interest={name}', f'onIncomingData in=1 data={name}',
             f'onOutgoingData out=2 data={name}', f'onIncomingInterest in={late} interest={name}']
    if refetch:
        trace.append(f'onOutgoingInterest out=1 interest={name}')
    trace += [f'onContentStoreHit interest={name}', f'onOutgoingData out={late} data={name}']
    (tmp_path / 'nfd.router.log').write_text('\n'.join(trace))
    result = verify(tmp_path, dict(actors=actors), {})
    assert ('cs' in result) == shared
    if shared:
        assert result['cs']['original_consumers'] == ['p2']
        assert result['cs']['consumers'] == ['p3']


def test_gradient_events_keep_segments_and_cs_nonces_separate():
    star = runpy.run_path(str(ROOT / 'Experiments/check-minindn-star.py'))
    peers = {str(i + 1): f'provider{i}' for i in range(4)}
    name = '/provider0/NDNSF-DI/tensor/request/r1/op/GRADIENT/rank/0/DATA/seg=0'
    other = name.replace('seg=0', 'seg=1')
    control = name.replace('/GRADIENT/', '/DECISION/')
    interest = name + '/sha256digest=' + 'a' * 64
    lines = [f'onIncomingInterest in=(2, 10.0.0.2:6363) interest={interest} nonce=abcd0001',
             f'onOutgoingInterest out=1 interest={interest} nonce=abcd0001',
             f'onIncomingInterest in=3 interest={interest} nonce=abcd0002',
             f'onIncomingData in=1 data={control}',
             f'onIncomingData in=1 data={name}',
             f'onOutgoingData out=2 data={name}',
             f'onOutgoingData out=3 data={name}',
             f'onIncomingInterest in=4 interest={interest} nonce=abcd0003',
             f'onContentStoreHit interest={interest} nonce=abcd0003',
             f'onOutgoingData out=4 data={name}']

    def parse(expected):
        trace = (f'1700000000.123456 DEBUG: [nfd.Forwarder] {line}\n' for line in lines)
        return star['gradient_events'](trace, peers, expected)

    events = parse({name, other})
    assert set(events) == {name}
    assert events[name][-2] == ('ContentStoreHit', None, 'abcd0003')
    readers = {'provider1', 'provider2', 'provider3'}
    result = star['gradient_packet'](events[name], 'provider0', readers)
    assert result['complete'] and result['arrivals'] == 1 and result['retries'] == 0
    assert result['pitSaved'] == 1 and result['csSaved'] == 1

    lines[-1] = f'onOutgoingData out=4 data={other}'
    with pytest.raises(ValueError):
        parse({name})
    split = parse({name, other})
    assert split[other] == [('OutgoingData', 'provider3', None)]
    assert not star['gradient_packet'](split[name], 'provider0', readers)['complete']
    lines[2] = lines[2].replace('a' * 64, 'b' * 64)
    with pytest.raises(ValueError):
        parse({name, other})


def test_gradient_trace_separates_site_readers_from_named_data(tmp_path, monkeypatch):
    verify = runpy.run_path(str(ROOT / 'Experiments/check-minindn-star.py'))['verify_gradients']
    faces = {('router', peer): (face, []) for face, peer in
             [('1', 'provider0'), ('2', 'provider1'), ('3', 'router2')]}
    monkeypatch.setitem(verify.__globals__, 'check_snapshot', lambda *_: faces)
    providers = [f'/test/p{i}' for i in range(4)]
    request = '/requester/r1'
    record = dict(sites='constrained', steps=1, identities=dict(providers=providers),
                  phases=dict(rounds=[dict(training_request_id=request, exit=0,
                                           evaluate=dict(exit=0))]))
    logs = [[] for _ in providers]
    lines = []
    for i, producer in enumerate(providers):
        role = f'trainer-{i}'
        name = (producer + '/NDNSF-DI/tensor/request/r1/attempt/1/round/0/phase/execute/'
                f'role/{role}/step/role-execution/layers/none/none/op/GRADIENT/rank/{i}/'
                f'batch/0/port/role-execution%2Fstep%2F0/rep/test{i}')
        envelope = dict(operation='GRADIENT', dataName=name, requestId=request, role=role,
                        segments=2, inlineFirstSegment=False, segmentManifest=False,
                        publishedDataPackets=3)
        logs[i].append('NDNSF_DI_TENSOR_ENVELOPE ' + json.dumps(envelope))
        for j, log in enumerate(logs):
            direction = 'publish-exact-ndn' if i == j else 'fetch-exact-ndn'
            log.append(f'NDNSF_DI_DEPENDENCY_OBJECT planned_name={name} session={request} '
                       f'status=ok producer={role} consumer=trainer-{j} direction={direction}')
        # A sees each B-side Producer and both B-side readers on face 3.
        owner = ['1', '2', '3', '3'][i]
        first, second = sorted({'1', '2', '3'} - {owner})
        for suffix in ('/MANIFEST', '/DATA/seg=0', '/DATA/seg=1'):
            packet = name + suffix
            lines.extend([f'onIncomingInterest in={first} interest={packet} nonce=01',
                          f'onOutgoingInterest out={owner} interest={packet} nonce=01',
                          f'onIncomingInterest in={second} interest={packet} nonce=02'])
            extra = i == 2 and suffix == '/MANIFEST'
            if extra:
                lines.append(f'onOutgoingInterest out=3 interest={packet} nonce=02')
            lines.extend([f'onIncomingData in={owner} data={packet}',
                          f'onOutgoingData out={first} data={packet}',
                          f'onOutgoingData out={second} data={packet}'])
            if extra:
                lines.extend([f'onIncomingData in=3 data={packet}',
                              f'onDataUnsolicited in=3 data={packet} decision=drop'])
            if i == 0 and suffix == '/DATA/seg=0':
                lines.extend([f'onIncomingInterest in=3 interest={packet} nonce=03',
                              f'onContentStoreHit interest={packet} nonce=03',
                              f'onOutgoingData out=3 data={packet}'])
    for i, log in enumerate(logs):
        (tmp_path / f'provider-{i}.log').write_text('\n'.join(log))

    def check(trace):
        data = '\n'.join(trace).encode()
        (tmp_path / 'nfd.router.log').write_bytes(data)
        record['gradientTrace'] = dict(complete=True, bytes=len(data), maxBytes=1 << 20,
                                       sha256='sha256:' + hashlib.sha256(data).hexdigest(),
                                       routerCs='on')
        return verify(tmp_path, {}, {}, record)

    result = check(lines)
    assert result['publications'] == 4 and result['fetches'] == 12
    assert result['siteTraffic'] == {
        'router/router2': dict(objects=2, logicalReads=4, manifest=dict(names=2, dataPackets=2),
                               segments=dict(names=4, dataPackets=5)),
        'router2/router': dict(objects=2, logicalReads=4, manifest=dict(names=2, dataPackets=3),
                               segments=dict(names=4, dataPackets=4))}
    with pytest.raises(ValueError, match='incomplete inter-site gradient'):
        check(lines[:-1])
    with pytest.raises(ValueError, match='incomplete inter-site gradient'):
        check([line.replace('IncomingData in=3', 'IncomingData in=2') for line in lines])
    with pytest.raises(ValueError, match='unexpected gradient name'):
        check([lines[0].replace('rep/test0', 'rep/unpublished')] + lines[1:])
    (tmp_path / 'provider-3.log').write_text('\n'.join(logs[3][1:]))
    with pytest.raises(ValueError, match='gradient reader cover'):
        check(lines)


def test_hierarchical_gradient_trace_requires_each_edge_and_only_group_crossings(tmp_path,
                                                                              monkeypatch):
    verify = runpy.run_path(str(ROOT / 'Experiments/check-minindn-star.py'))['verify_gradients']
    faces = {('router', peer): (face, []) for face, peer in
             [('1', 'provider0'), ('2', 'provider1'), ('3', 'router2')]}
    monkeypatch.setitem(verify.__globals__, 'check_snapshot', lambda *_: faces)
    providers = [f'/test/p{i}' for i in range(4)]
    request = '/requester/r1'
    record = dict(sites='constrained', hierarchical=True, steps=1, identities=dict(providers=providers),
                  phases=dict(rounds=[dict(training_request_id=request, exit=0,
                                           evaluate=dict(exit=0))]))
    logs = [[] for _ in providers]
    names = {}
    lines = []
    for writer, reader, stage in [(1, 0, 'UP'), (3, 2, 'UP'), (0, 2, 'GROUP'),
                                  (2, 0, 'GROUP'), (0, 1, 'DOWN'), (2, 3, 'DOWN')]:
        op = 'GRADIENT_' + stage
        role = f'trainer-{writer}'
        name = (providers[writer] + '/NDNSF-DI/tensor/request/r1/attempt/1/round/0/phase/execute/'
                f'role/{role}/step/role-execution/layers/none/none/op/{op}/rank/{writer}/'
                f'batch/0/port/role-execution%2Fstep%2F0/rep/test{writer}')
        names[writer, reader] = name
        envelope = dict(operation=op, dataName=name, requestId=request, role=role,
                        segments=1, inlineFirstSegment=False, segmentManifest=False,
                        publishedDataPackets=2)
        logs[writer].append('NDNSF_DI_TENSOR_ENVELOPE ' + json.dumps(envelope))
        receipt = (f'NDNSF_DI_DEPENDENCY_OBJECT planned_name={name} session={request} '
                   f'status=ok producer={role} consumer=trainer-{reader} direction=')
        logs[writer].append(receipt + 'publish-exact-ndn')
        logs[reader].append(receipt + 'fetch-exact-ndn')
        if writer >= 2 and reader >= 2:
            continue
        source, target = (min(i + 1, 3) for i in (writer, reader))
        for suffix in ('/MANIFEST', '/DATA/seg=0'):
            packet = name + suffix
            lines.extend([f'onIncomingInterest in={target} interest={packet} nonce=01',
                          f'onOutgoingInterest out={source} interest={packet} nonce=01',
                          f'onIncomingData in={source} data={packet}',
                          f'onOutgoingData out={target} data={packet}'])

    def check(trace):
        for i, log in enumerate(logs):
            (tmp_path / f'provider-{i}.log').write_text('\n'.join(log))
        data = '\n'.join(trace).encode()
        (tmp_path / 'nfd.router.log').write_bytes(data)
        record['gradientTrace'] = dict(complete=True, bytes=len(data), maxBytes=1 << 20,
                                       sha256='sha256:' + hashlib.sha256(data).hexdigest(),
                                       routerCs='on')
        return verify(tmp_path, {}, {}, record)

    result = check(lines)
    assert result['publications'] == result['fetches'] == 6
    for direction in ('router/router2', 'router2/router'):
        assert result['siteTraffic'][direction] == dict(
            objects=1, logicalReads=1, manifest=dict(names=1, dataPackets=1),
            segments=dict(names=1, dataPackets=1))
    assert result['totals']['segments']['names'] == 4
    for edge in ((2, 3), (3, 2)):
        obj = result['objects'][names[edge]]
        assert obj['observation'] == 'provider-receipts-only' and obj['packets'] == {}
    with pytest.raises(ValueError, match='B-local gradient'):
        check(lines + [f'onIncomingData in=3 data={names[2, 3]}/MANIFEST'])
    with pytest.raises(ValueError, match='A-local gradient'):
        check(lines + [f'onOutgoingData out=3 data={names[1, 0]}/MANIFEST'])
    with pytest.raises(ValueError, match='incomplete inter-site gradient'):
        check([line for line in lines if names[2, 0] not in line])
    with pytest.raises(ValueError, match='incomplete gradient'):
        check(lines[:-1])
    record['hierarchical'] = False
    with pytest.raises(ValueError, match='unexpected gradient writer'):
        check(lines)
    record['hierarchical'] = True
    # Move a B-local fetch receipt to another role, keeping all packet names intact.
    receipt = logs[3].pop()
    logs[1].append(receipt.replace('consumer=trainer-3', 'consumer=trainer-1'))
    with pytest.raises(ValueError, match='gradient reader cover'):
        check(lines)


@pytest.mark.parametrize('options, reason', [
    (['--dataset', 'qwen'], '--binary-optimizer-digest requires'),
    (['--hierarchical'], '--binary-optimizer-digest requires'),
    (['--dataset', 'qwen', '--hierarchical', '--providers', '2'], '--hierarchical requires'),
    (['--dataset', 'qwen', '--hierarchical', '--mode', 'fedavg'],
     '--binary-optimizer-digest requires'),
])
def test_binary_optimizer_digest_rejects_incompatible_launcher_options(tmp_path, monkeypatch,
                                                                     options, reason):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    launch = runpy.run_path(str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['main']
    work = tmp_path / 'run'
    with pytest.raises(SystemExit, match=reason):
        launch(['--work-root', str(work), '--providers', '4', '--binary-optimizer-digest', *options])
    assert not work.exists()


def test_slow_provider_keeps_other_cpu_sets_unchanged(tmp_path, monkeypatch):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    allocate = runpy.run_path(
        str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['provider_cpu_sets']
    # Two sockets, each with four SMT cores. Siblings are eight CPU IDs apart.
    for cpu in range(16):
        topology = tmp_path / f'cpu{cpu}/topology'
        topology.mkdir(parents=True)
        (topology / 'physical_package_id').write_text(str(cpu % 8 // 4))
        (topology / 'core_id').write_text(str(cpu % 4))
    monkeypatch.setattr(os, 'sched_getaffinity', lambda pid: set(range(16)), raising=False)
    monkeypatch.setitem(allocate.__globals__, 'Path',
                        lambda path: tmp_path / Path(path).relative_to('/sys/devices/system/cpu'))
    normal = [[0, 1, 8, 9], [2, 3, 10, 11], [4, 5, 12, 13], [6, 7, 14, 15]]
    assert allocate(2) == normal[:2]
    assert allocate(4) == normal
    for slow in range(4):
        expected = normal.copy()
        expected[slow] = normal[slow][:1]
        assert allocate(4, slow_provider_index=slow) == expected
    assert allocate(4, slow_provider_index=None) == normal


@pytest.mark.parametrize('options', [
    ['--slow-provider-index', '-1'],
    ['--slow-provider-index', '4'],
    ['--dataset', 'synthetic'],
    ['--dataset', 'digits'],
    ['--providers', '3'],
    ['--mode', 'sync-dp'],
    ['--placement', 'dynamic'],
    ['--sites', 'fast', '--placement', 'dynamic'],
    ['--scenario', 'cancel'],
    ['--scenario', 'missing-member'],
])
def test_slow_provider_rejects_incompatible_options(tmp_path, monkeypatch, options):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    launch = runpy.run_path(str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['main']
    monkeypatch.setattr(os, 'geteuid', lambda: 1000)
    work = tmp_path / 'run'
    with pytest.raises(SystemExit, match='--slow-provider-index'):
        launch(['--work-root', str(work), '--dataset', 'qwen', '--mode', 'fedavg',
                '--providers', '4', '--placement', 'fixed', '--slow-provider-index', '0', *options])
    assert not work.exists()


def test_slow_provider_requires_fixed_placement_or_sites(tmp_path, monkeypatch):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    launch = runpy.run_path(str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['main']
    monkeypatch.setattr(os, 'geteuid', lambda: 1000)
    args = ['--work-root', str(tmp_path / 'run'), '--dataset', 'qwen', '--mode', 'fedavg',
            '--providers', '4', '--slow-provider-index', '3']
    with pytest.raises(SystemExit, match='--slow-provider-index'):
        launch(args)
    # Valid options reach the privilege check without starting MiniNDN.
    for options in (['--placement', 'fixed'], ['--sites', 'fast'], ['--sites', 'constrained']):
        with pytest.raises(SystemExit, match='MiniNDN requires root'):
            launch(args + options)


def test_compact_shards_require_two_block_qwen(tmp_path, monkeypatch):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    launcher = runpy.run_path(str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))
    with pytest.raises(SystemExit, match='--compact-shards requires --dataset qwen'):
        launcher['main'](['--work-root', str(tmp_path), '--compact-shards'])
    for schema in ('qwen-down-lora-v1', 'qwen-up-down-lora-v1'):
        with pytest.raises(SystemExit, match='requires the two-block Qwen recipe'):
            launcher['audit_qwen_batches'](dict(schema=schema), [tmp_path], compact_shards=True)


def test_qwen_global_batch_matches_prepared_manifest(monkeypatch):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    batch = runpy.run_path(
        str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['qwen_global_batch']
    legacy = dict(schema='qwen-up-down-lora-v1', steps=16)
    assert batch(legacy, {}) == batch(dict(legacy, global_batch=8), {}) == 8
    with pytest.raises(SystemExit, match='global_batch'):
        batch(dict(legacy, global_batch=16))
    full = dict(schema='qwen-two-block-lora-v1', steps=16, global_batch=16)
    assert batch(full, dict(global_batch=16)) == 16
    for value in (None, True, '16', 16.0, 4, 12, 32):
        with pytest.raises(SystemExit, match='global_batch'):
            batch(dict(full, global_batch=value))
    for steps in (15, 17, 32):
        with pytest.raises(SystemExit, match='global_batch'):
            batch(dict(full, steps=steps))
    for manifest in ({}, dict(global_batch=8), dict(global_batch=16.0)):
        with pytest.raises(SystemExit, match='global_batch'):
            batch(full, manifest)


def test_qwen_fedavg_recipe_separates_local_steps_from_global_rounds(monkeypatch):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    check = runpy.run_path(
        str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['check_qwen_recipe']
    # Source row contents are checked separately against the prepared shard files.
    sources = [[{}] * 128 for _ in range(2)]
    recipe = dict(schema='qwen-two-block-lora-v1', steps=32, shards=sources)
    legacy = dict(recipe, adam_epsilon=1e-4)
    fed = dict(recipe, optimizer='sgd', mode='fedavg', local_steps=32, rounds=1)
    assert check(legacy, 'sync-dp', 4, 3) == (32, 0)
    for k in (1, 2, 4, 8, 16, 32):
        r = 32 // k
        assert check(dict(fed, local_steps=k, rounds=r), 'fedavg', 4, r) == (0, r)
    sync = dict(fed, mode='sync-dp', rounds=0, local_steps=1)
    assert check(sync, 'sync-dp', 4, 3) == (32, 0)
    adaptive = dict(fed, optimizer='local-adamw', local_steps=8, rounds=4, adam_epsilon=1e-4)
    assert check(adaptive, 'fedavg', 4, 4) == (0, 4)
    for change in [dict(adam_epsilon=None), dict(adam_epsilon=1e-8), dict(lookahead_roles=[1]),
                   dict(optimizer_digest='state'), dict(mode='sync-dp')]:
        with pytest.raises(SystemExit):
            check(dict(adaptive, **change), 'fedavg', 4, 4)
    with pytest.raises(SystemExit):
        check(dict(sync, optimizer='local-adamw', adam_epsilon=1e-4), 'sync-dp', 4, 3)
    ahead = dict(fed, local_steps=8, rounds=4, lookahead_roles=[1, 2])
    assert check(ahead, 'fedavg', 4, 4) == (0, 4)
    for roles in [None, 1, [], [0], [4], [2, 1], [1, 1], [True], [1.0]]:
        with pytest.raises(SystemExit, match='lookahead'):
            check(dict(ahead, lookahead_roles=roles), 'fedavg', 4, 4)
    for base in [legacy, sync, fed]:
        with pytest.raises(SystemExit, match='lookahead'):
            check(dict(base, lookahead_roles=[1]), base.get('mode', 'sync-dp'), 4, 1)
    for partition in ('mild', 'severe', 'unequal'):
        widths = [1, 2, 2, 3] if partition == 'unequal' else [2] * 4
        layout = dict(partition=partition, role_batch_rows=widths)
        assert check(dict(fed, **layout), 'fedavg', 4, 1) == (0, 1)
        for base in (legacy, sync):
            with pytest.raises(SystemExit):
                check(dict(base, **layout), 'sync-dp', 4, 3)
        with pytest.raises(SystemExit):
            check(dict(fed, local_steps=16, rounds=2, **layout), 'fedavg', 4, 2)
    for layout in (dict(partition='unequal'), dict(role_batch_rows=[2] * 4),
                   dict(partition='balanced', role_batch_rows=[2] * 4),
                   dict(partition='mild', role_batch_rows=[1, 2, 2, 3]),
                   dict(partition='severe', role_batch_rows=[2, 2, 2, 2.0])):
        with pytest.raises(SystemExit):
            check(dict(fed, **layout), 'fedavg', 4, 1)
    for widths in (None, [2] * 4, [3, 2, 2, 1], [1, 2, 2], [True, 2, 2, 3]):
        with pytest.raises(SystemExit):
            check(dict(fed, partition='unequal', role_batch_rows=widths), 'fedavg', 4, 1)
    for change in (dict(local_steps=2), dict(rounds=1), dict(optimizer_digest='state')):
        with pytest.raises(SystemExit):
            check(dict(sync, **change), 'sync-dp', 4, 3)
    for mode, providers, rounds in [('sync-dp', 4, 1), ('fedavg', 2, 1),
                                    ('fedavg', 4, None), ('fedavg', 4, 2)]:
        with pytest.raises(SystemExit):
            check(fed, mode, providers, rounds)
    with pytest.raises(SystemExit):
        check(legacy, 'fedavg', 4, 1)
    with pytest.raises(SystemExit):
        check(dict(legacy, local_steps=32), 'sync-dp', 4, 3)
    for key in ('mode', 'optimizer', 'steps', 'local_steps', 'rounds'):
        incomplete = fed.copy()
        del incomplete[key]
        with pytest.raises(SystemExit):
            check(incomplete, 'fedavg', 4, 1)
    for change in (dict(schema='qwen-up-down-lora-v1'), dict(optimizer='adamw'),
                   dict(mode='sync-dp'), dict(adam_epsilon=1e-4), dict(global_batch=8),
                   dict(steps=31), dict(local_steps=16), dict(local_steps=32.0),
                   dict(local_steps=0), dict(local_steps=3), dict(local_steps=True),
                   dict(rounds=True), dict(rounds=2), dict(shards=sources[:1]),
                   dict(shards=[sources[0], sources[1][:-1]])):
        with pytest.raises(SystemExit):
            check(dict(fed, **change), 'fedavg', 4, 1)


def test_qwen_single_pass_ranges(monkeypatch):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    check = runpy.run_path(
        str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['check_qwen_ranges']
    roles = [dict(shard=dict(rows=64),
                  step_ranges=[dict(begin=i * 8, count=8) for i in range(8)]) for _ in range(4)]
    manifest = dict(roles=roles, geometry=dict(batch_rows=2))
    recipe = dict(local_steps=4)
    check(recipe, manifest)
    check(dict(recipe, adam_epsilon=1e-4), dict(manifest, adam_epsilon=1e-4))
    for changed in (manifest, dict(manifest, adam_epsilon=1e-8)):
        with pytest.raises(SystemExit, match='epsilon'):
            check(dict(recipe, adam_epsilon=1e-4), changed)
    ahead = dict(recipe, lookahead_roles=[1, 2])
    check(ahead, dict(manifest, lookahead_roles=[1, 2]))
    for changed in [manifest, dict(manifest, lookahead_roles=[1, 3]),
                    dict(manifest, lookahead_roles=[True, 2])]:
        with pytest.raises(SystemExit, match='lookahead'):
            check(ahead, changed)
    for begin, count in [(0, 8), (9, 8), (8, 7), (8, 8.0)]:
        roles[2]['step_ranges'][1] = dict(begin=begin, count=count)
        with pytest.raises(SystemExit, match='ranges'):
            check(recipe, manifest)
    roles[2]['step_ranges'][1] = dict(begin=8, count=8)
    roles[3]['step_ranges'].pop()
    with pytest.raises(SystemExit, match='ranges'):
        check(recipe, manifest)

    def partition_case(partition, widths):
        layout = dict(partition=partition, role_batch_rows=widths)
        recipe = dict(local_steps=32, **layout)
        roles = [dict(shard=dict(rows=32 * width), step_ranges=[dict(begin=0, count=32 * width)])
                 for width in widths]
        manifest = dict(roles=roles, geometry=dict(batch_rows=2), **layout)
        check(recipe, manifest)
        for key in layout:
            with pytest.raises(SystemExit):
                check(recipe, {k: v for k, v in manifest.items() if k != key})
        with pytest.raises(SystemExit):
            check(dict(local_steps=32), manifest)
        return recipe, manifest

    mild, _ = partition_case('mild', [2] * 4)
    _, severe = partition_case('severe', [2] * 4)
    with pytest.raises(SystemExit):
        check(mild, severe)
    recipe, manifest = partition_case('unequal', [1, 2, 2, 3])
    roles = manifest['roles']
    for change in (dict(role_batch_rows=[2] * 4),
                   dict(role_batch_rows=[True, 2, 2, 3]), dict(geometry=dict(batch_rows=1)),
                   dict(geometry=dict(batch_rows=2.0)),
                   dict(roles=roles[::-1])):
        with pytest.raises(SystemExit):
            check(recipe, dict(manifest, **change))
    for change in (dict(shard=dict(rows=64)), dict(shard=dict(rows=32.0)),
                   dict(step_ranges=[dict(begin=0, count=64)])):
        with pytest.raises(SystemExit):
            check(recipe, dict(manifest, roles=[dict(roles[0], **change), *roles[1:]]))


def test_qwen_round_binds_stateless_sgd_and_preserves_adamw(tmp_path, monkeypatch):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    check = runpy.run_path(
        str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['check_qwen_round']
    result = tmp_path / 'result/training-result.bin'
    result.parent.mkdir()
    parameter = 'sha256:' + '1' * 64
    optimizer = 'sha256:' + '2' * 64
    report = 'REPORT total=1 passed=1 failed=0 first_failure=none'
    evaluation = dict(command=['probe', 'evaluate'], timeout=False, parameter_digest=parameter,
                      checks=['CHECK new-process-result-load PASS', report])

    def prepare(**fields):
        # Recompute the wire digest even for forged state, so the state check must reject it.
        payload = dict(request_id='/request', parameter_digest=parameter, **fields)
        wire = json.dumps(payload).encode()
        result.write_bytes(wire)
        return dict(command=['probe', 'verify'], round=1, timeout=False, training_us=10,
                    training_request_id='/request', parameter_digest=parameter,
                    result_digest='sha256:' + hashlib.sha256(wire).hexdigest(),
                    checks=['CHECK result-reload PASS', report])

    training = prepare()
    check(tmp_path, training, evaluation, optimizer='sgd')
    check(tmp_path, training, evaluation, optimizer='local-adamw')
    assert 'optimizer_digest' not in training
    with pytest.raises(RuntimeError):
        check(tmp_path, training, evaluation)
    for forged in (None, '', optimizer):
        with pytest.raises(RuntimeError):
            check(tmp_path, prepare(optimizer_digest=forged), evaluation, optimizer='local-adamw')
        with pytest.raises(RuntimeError):
            check(tmp_path, prepare(optimizer_digest=forged), evaluation, optimizer='sgd')
    training = prepare()
    for receipt in (training, evaluation):
        receipt['optimizer_digest'] = optimizer
        with pytest.raises(RuntimeError):
            check(tmp_path, training, evaluation, optimizer='sgd')
        del receipt['optimizer_digest']
    with pytest.raises(RuntimeError):
        check(tmp_path, training, dict(evaluation, parameter_digest=optimizer), optimizer='sgd')
    with pytest.raises(RuntimeError):
        check(tmp_path, dict(training, training_request_id='/old'), evaluation, optimizer='sgd')
    training = prepare(optimizer_digest=optimizer)
    check(tmp_path, training, evaluation)
    assert training['optimizer_digest'] == optimizer


@pytest.mark.parametrize('compact,batch,unequal', [
    (False, 8, False), (True, 8, False), (True, 16, False), (False, 8, True), (True, 8, True)])
def test_qwen_two_block_batch_oracle_checks_sequence_and_role_order(tmp_path, monkeypatch,
                                                                    compact, batch, unequal):
    monkeypatch.setattr(sys, 'path', sys.path.copy())
    audit = runpy.run_path(
        str(ROOT / 'Experiments/NDNSF_DI_InstalledTraining_Minindn.py'))['audit_qwen_batches']
    rows, prepared, wires = [], [], []
    for i in range(batch):
        length = 1 if i < 4 else 64
        values = [i + 1] + [0] * 65535 + [length]
        labels = [int(j == i % 4) for j in range(4)]
        rows.append(dict(x=values, label=i % 4))
        prepared.append(dict(features=values, labels=labels))
        wires.append(struct.pack('<f', i + 1) + bytes(4 * 65535) +
                     struct.pack('<5f', length, *labels))
    # Rotate the rows so a repeated or skipped step changes the expected digest.
    steps = 16 if batch == 16 else (2 if unequal else 1)
    order = [[(step + i) % batch for i in range(batch)] for step in range(steps)]
    digests = ['sha256:' + hashlib.sha256(b''.join(wires[i] for i in step)).hexdigest()
               for step in order]
    sources = [[rows[i] for step in order for i in step[start:start + 4]]
               for start in range(0, batch, 4)]
    recipe = dict(schema='qwen-two-block-lora-v1', steps=steps, shards=sources)
    if batch == 16:
        recipe['global_batch'] = batch
    if unequal:
        recipe.update(partition='unequal', role_batch_rows=[1, 2, 2, 3])
    for replicas in ((4,) if unequal else (1, 4)):
        paths = []
        start = 0
        for local in recipe.get('role_batch_rows', [batch // replicas] * replicas):
            samples = [prepared[i] for step in order for i in step[start:start + local]]
            count = len(samples)
            if compact:
                path = tmp_path / f'shard-{replicas}-{start}' / 'v2.shard'
                path.parent.mkdir()
                with path.open('wb') as stream:
                    stream.write(b'NDITB001\x02\0\0\0')
                    for field in ('features', 'labels'):
                        name = f'ndnsf-di-training-shard-f32le-v2/{path.parent.name}/v2/{field}'
                        width = len(samples[0][field])
                        stream.write(struct.pack(f'<I{len(name)}sIIqqQ', len(name), name.encode(),
                                                 1, 2, count, width, count * width * 4))
                        for row in samples:
                            stream.write(struct.pack(f'<{width}f', *row[field]))
            else:
                path = tmp_path / f'{start}.shard'
                path.write_text(json.dumps(dict(samples=samples)))
            paths.append(path)
            start += local
        assert audit(recipe, paths, compact) == digests
    if unequal:
        with pytest.raises(SystemExit):
            audit(recipe, paths[::-1], compact)
        with pytest.raises(SystemExit, match='differs from recipe'):
            audit(recipe, [paths[0], paths[2], paths[1], paths[3]], compact)
        return
    with pytest.raises(SystemExit, match='differs from recipe'):
        audit(recipe, paths[::-1], compact)
    if batch == 16:
        for invalid in (sources[:2], sources + sources[:1], [sources[0][1:], *sources[1:]]):
            with pytest.raises(SystemExit, match='source shards'):
                audit(dict(recipe, shards=invalid), paths, compact)
        return
    if compact:
        path = paths[0]
        data = path.read_bytes()
        for invalid in (data[:-1], data + b'x', data.replace(b'/v2/', b'/v1/', 1),
                        data.replace(b'/features', b'/switched', 1),
                        data.replace(struct.pack('<q', 65537), struct.pack('<q', 65536), 1)):
            path.write_bytes(invalid)
            with pytest.raises(SystemExit, match='compact Qwen shard'):
                audit(recipe, paths, compact)
        path.write_bytes(data[:-1] + b'\x01')
        with pytest.raises(SystemExit, match='differs from recipe'):
            audit(recipe, paths, compact)
        path.write_bytes(data)
    for index, value in [(-1, 0), (-1, 1.5), (-1, 65), (1024, 1), (32, float('inf'))]:
        original = rows[0]['x'][index]
        rows[0]['x'][index] = value
        with pytest.raises(SystemExit, match='invalid Qwen two-block feature'):
            audit(recipe, paths, compact)
        rows[0]['x'][index] = original
    rows[0]['x'].pop()
    with pytest.raises(SystemExit, match='invalid Qwen batch layout'):
        audit(recipe, paths, compact)


def test_fedavg_accounting_distinguishes_single_pass_and_repeated_epochs(tmp_path):
    summarize = runpy.run_path(
        str(ROOT / 'Experiments/recipes/summarize-spec294-accounting.py'))['summarize_work_root']
    evidence = tmp_path / 'evidence'
    evidence.mkdir()
    (evidence / 'probe-prepare.log').write_text('LAYOUT_ROUNDS 8\n' + ''.join(
        f'SHARD_ROLE role={i} id=s{i} version=v2 rows=64 digest=d{i}\n' for i in range(4)))
    (evidence / 'probe-verify.log').write_text('REPORT total=1 passed=1 failed=0\n')
    for dataset, local, samples in [('synthetic', None, 2048), ('qwen', 4, 256),
                                    ('qwen', None, None), ('qwen', 8, None)]:
        record = dict(mode='fedavg', rounds=8, providers=4, dataset=dataset,
                      phases=dict(verify=dict(exit=0)))
        if local is not None:
            record.update(optimizer='sgd', local_steps=local)
            adaptive = dict(record, optimizer='local-adamw', adam_epsilon=1e-4)
            (evidence / 'record.json').write_text(json.dumps(adaptive))
            assert summarize(tmp_path)['samples']['effectiveSamples'] == samples
        (evidence / 'record.json').write_text(json.dumps(record))
        assert summarize(tmp_path)['samples']['effectiveSamples'] == samples


@pytest.mark.parametrize('binary,compact', [(None, False), (False, True), (True, False)])
def test_training_accounting_keeps_ready_and_final_optimizer_digests_separate(tmp_path, binary,
                                                                            compact):
    summarize = runpy.run_path(
        str(ROOT / 'Experiments/recipes/summarize-spec294-accounting.py'))['summarize_work_root']
    evidence = tmp_path / 'evidence'
    evidence.mkdir()
    record = dict(mode='sync-dp', providers=4, dataset='qwen', hierarchical=True)
    if compact:
        record['compact_shards'] = True
    phases = {'training-parameter-digest': dict(exclusiveWallNs=1100000, wallNs=9900000)}
    if binary is not None:
        record['configuration'] = dict(binaryOptimizerDigest=binary)
        phases['training-ready-optimizer-digest'] = dict(exclusiveWallNs=2300000)
        phases['training-result-optimizer-digest'] = dict(exclusiveWallNs=4100000)
    (evidence / 'record.json').write_text(json.dumps(record))
    row = dict(type='request', role='trainer-0', provider='/test/provider0',
               workStatistics=dict(phases=phases))
    (evidence / 'provider-statistics-provider0.jsonl').write_text(json.dumps(row) + '\n')
    summary = summarize(tmp_path)
    assert summary['configuration']['binaryOptimizerDigest'] is (binary is True)
    assert summary['configuration']['compactShards'] is compact
    split = summary['phaseSplitMs']['trainer-0']
    assert split['training-parameter-digest'] == 1.1
    assert split['training-ready-optimizer-digest'] == (None if binary is None else 2.3)
    assert split['training-result-optimizer-digest'] == (None if binary is None else 4.1)


def test_training_wait_counts_require_complete_kinds_and_preserve_legacy_totals():
    script = ROOT / 'Experiments/recipes/summarize-spec294-accounting.py'
    wait = runpy.run_path(str(script))['summarize_training_wait']
    work = dict(phaseComplete=True, phases={'role-training': dict(calls=4)})
    assert wait({})['calls'] is None
    assert wait(work)['calls'] == 0 and wait(work)['byKind'] == {}
    work['phases']['role-training-wait'] = dict(calls=3, exclusiveWallNs=110)
    legacy = wait(work)
    assert legacy['calls'] == 3 and legacy['byKind'] is None and legacy['coverageMatches'] is None
    work['counts'] = {'training-wait-GRADIENT_DOWN-calls': 2, 'training-wait-GRADIENT_DOWN-ns': 70,
                      'training-wait-READY-calls': 1, 'training-wait-READY-ns': 32}
    result = wait(work)
    assert result['coverageMatches'] and result['scopeMinusClassifiedNs'] == 8
    assert result['byKind']['GRADIENT_DOWN'] == {'calls': 2, 'ns': 70}
    work['counts']['training-wait-READY-calls'] = 2
    assert wait(work)['coverageMatches'] is False
    work['counts']['training-wait-READY-calls'] = 1
    del work['counts']['training-wait-READY-ns']
    assert wait(work)['coverageMatches'] is False


def test_training_accounting_uses_matching_trainer_zero_interval_once_per_round(tmp_path):
    summarize = runpy.run_path(
        str(ROOT / 'Experiments/recipes/summarize-spec294-accounting.py'))['summarize_work_root']
    evidence = tmp_path / 'evidence'
    evidence.mkdir()
    (evidence / 'record.json').write_text(json.dumps(dict(verify_repeat=2)))
    history = ''
    for index, span in enumerate((7, 11), 1):
        (evidence / f'probe-verify-{index}.log').write_text(
            f'NOTE training-request-id=req{index}\nNOTE training-us=20000\n')
        directory = evidence / f'round-{index}'
        directory.mkdir()
        for role, request, duration in [('trainer-0', f'req{index}', span),
                                        ('trainer-1', f'req{index}', 13),
                                        ('trainer-0', f'other{index}', 17)]:
            phases = {'role-training': dict(firstStartedSteadyNs=10, exclusiveWallNs=300,
                                            lastFinishedSteadyNs=10 + duration * 1000000),
                      'role-training-wait': dict(calls=1, exclusiveWallNs=5000000)}
            history += json.dumps(dict(type='request', role=role, requestId=request,
                                       workStatistics=dict(phases=phases))) + '\n'
        (directory / 'provider-statistics.jsonl').write_text(history)
    rounds = summarize(tmp_path)['rounds']
    assert [(r['verify']['trainer0SpanMs'], r['verify']['outsideTrainer0Ms'])
            for r in rounds] == [(7, 13), (11, 9)]
    assert rounds[-1]['providerRequests'][-1]['trainingWait']['calls'] == 1


def test_training_objects_include_both_leaders_and_one_final_confirmation_per_member():
    import runpy
    estimate = runpy.run_path(
        str(ROOT / 'Experiments/recipes/summarize-spec294-accounting.py'))['c4_expectation']
    flat = estimate('sync-dp', 4, 32, 0)
    assert (flat['total_pub'], flat['total_recv']) == (419, 867)
    tree = estimate('sync-dp', 4, 32, 0, hierarchical=True)
    assert (tree['total_pub'], tree['total_recv']) == (483, 675)
    assert (tree['coordinator_pub'], tree['coordinator_recv']) == (160, 259)
    assert (tree['leader_pub'], tree['leader_recv']) == (129, 160)
    assert (tree['member_pub'], tree['member_recv']) == (97, 128)
    fed = estimate('fedavg', 4, 0, 4, hierarchical=True)
    assert (fed['total_pub'], fed['total_recv'], fed['remote_contributions']) == (55, 87, 12)
    assert (fed['coordinator_pub'], fed['coordinator_recv']) == (16, 35)
    assert (fed['leader_pub'], fed['leader_recv']) == (13, 20)
    assert (fed['member_pub'], fed['member_recv']) == (13, 16)
    for mode, count in [('fedavg', 4), ('sync-dp', 2)]:
        with pytest.raises(ValueError):
            estimate(mode, count, 32, 0, hierarchical=True)


def test_gradient_packet_counts_distinct_readers_per_arrival():
    packet = runpy.run_path(str(ROOT / 'Experiments/check-minindn-star.py'))['gradient_packet']
    owner, first, second, last = (f'provider{i}' for i in range(4))

    def measure(events):
        return packet(events, owner, {first, second, last})

    pending = [('IncomingInterest', first, 'abcd0001'), ('OutgoingInterest', owner, 'abcd0001'),
               ('IncomingInterest', second, 'abcd0002')]
    delivery = [('IncomingData', owner, None), ('OutgoingData', first, None),
                ('OutgoingData', second, None)]
    late = [('IncomingInterest', last, 'abcd0003')]
    sent = [('OutgoingData', last, None)]
    refetch = [('OutgoingInterest', owner, 'abcd0003'), ('IncomingData', owner, None)]
    result = measure(pending + delivery + late + refetch + sent)
    assert result['complete'] and result['arrivals'] == 2
    assert result['pitSaved'] == 1 and result['csSaved'] == 0

    hit = [('ContentStoreHit', None, 'abcd0003')]
    retry = [('IncomingInterest', first, 'abcd0004')]
    repeated = measure(pending + retry + delivery + late + hit + sent)
    assert repeated['complete'] and repeated['retries'] == 1
    assert repeated['pitSaved'] == 1 and repeated['csSaved'] == 1
    cached = late + hit + sent
    reissued = retry + [('OutgoingInterest', owner, 'abcd0004')] + delivery[:2]
    row = measure(pending + delivery + reissued + cached)
    assert row['complete'] and row['arrivals'] == 2 and row['repeated'] == 1
    assert row['duplicates'] == row['pitSaved'] == row['csSaved'] == 1
    overlap = pending + [('OutgoingInterest', owner, 'abcd0002')] + delivery + cached
    extra = overlap + [('IncomingData', owner, None)]
    assert not measure(extra)['complete']
    for receipt in [('DataUnsolicited', owner, None), ('PitMatch', None, None)]:
        row = measure(extra + [receipt])
        assert row['complete'] and row['arrivals'] == 2 and row['redundant'] == 1
        assert row['discarded'] == int(receipt[0] == 'DataUnsolicited')
        assert row['pitSaved'] == row['csSaved'] == 1
    for invalid in (pending[:1] + pending[2:] + delivery + cached,
                    pending[:1] + [('OutgoingInterest', owner, 'bad')] + pending[2:] + delivery + cached,
                    pending + [('IncomingData', second, None)] + delivery[1:] + cached,
                    pending + delivery[:2] + delivery[1:] + cached,
                    pending + delivery + late + [('ContentStoreHit', None, 'abcd0002')] + sent,
                    pending + delivery + late + sent,
                    cached + pending + delivery):
        result = measure(invalid)
        assert not result['complete'], invalid
        assert result['pitSaved'] == result['csSaved'] == 0


@pytest.mark.parametrize('port', [True, 0, 65536, '6364', 6364])
def test_minindn_fast_port_requires_a_dedicated_router(ops, minindn_deployment, port):
    parser, _ = ops
    base, config = minindn_deployment
    config['nodes'][0]['fast_tensor_port'] = port
    with pytest.raises(parser.DeploymentConfigError, match='fast_tensor_port'):
        parser.load_deployment(write_config(base, config))


def test_minindn_fast_router_requires_installed_binary(ops, minindn_deployment):
    parser, _ = ops
    base, config = minindn_deployment
    router = copy.deepcopy(config['nodes'][0])
    router.update(id='router', host='router', fast_tensor_port=6364)
    router['nfd']['socket'] = 'router.sock'
    config['nodes'].append(router)
    topology = base / 'topology.conf'
    topology.write_text('[nodes]\na: _\nb: _\nrouter: _\n[links]\na:router  \nb:router  \n')
    config['platform']['topology_sha256'] = 'sha256:' + hashlib.sha256(topology.read_bytes()).hexdigest()
    with pytest.raises(parser.DeploymentConfigError, match='missing: fast-ndn-forwarding'):
        parser.load_deployment(write_config(base, config))
    binary = base / 'release/bin/fast-ndn-forwarding'
    binary.write_bytes(b'udp')
    binary.chmod(0o755)
    manifest = base / 'installed.json'
    ledger = json.loads(manifest.read_text())
    ledger['files'][str(binary)] = dict(installed=dict(kind='file', mode=0o755,
        sha256=hashlib.sha256(binary.read_bytes()).hexdigest()))
    manifest.write_text(json.dumps(ledger))
    parser.load_deployment(write_config(base, config))
    config['platform']['forwarder'] = 'fast'
    with pytest.raises(parser.DeploymentConfigError, match='platform.forwarder'):
        parser.load_deployment(write_config(base, config))
    del router['fast_tensor_port']
    router['nfd']['cs_max_packets'] = 65537
    with pytest.raises(parser.DeploymentConfigError, match='platform.forwarder'):
        parser.load_deployment(write_config(base, config))
    router['nfd']['cs_max_packets'] = 1024
    for mtu in (True, 67, '9000', 65536):
        config['platform']['mtu'] = mtu
        with pytest.raises(parser.DeploymentConfigError, match='platform.mtu'):
            parser.load_deployment(write_config(base, config))
    config['platform']['mtu'] = 9000
    parser.load_deployment(write_config(base, config))
    binary.write_bytes(b'changed')
    with pytest.raises(parser.DeploymentConfigError, match='mismatch: fast-ndn-forwarding'):
        parser.load_deployment(write_config(base, config))


def test_minindn_cs_capacity_is_explicit_per_forwarder(ops, minindn_deployment):
    parser, _ = ops
    cluster = importlib.import_module('_spec217_ops.cluster')
    base, config = minindn_deployment
    nfd = config['nodes'][1]['nfd']
    for bad in (True, -1, '1024', 0.5):
        nfd['cs_max_packets'] = bad
        with pytest.raises(parser.DeploymentConfigError, match='cs_max_packets'):
            parser.load_deployment(write_config(base, config))
    nfd['cs_max_packets'] = 1024
    parsed = parser.load_deployment(write_config(base, config))
    assert 'cs_max_packets' not in parsed['nodes'][0]['nfd']
    assert 'cs_max_packets 0 ' in cluster._nfd_config('/tmp/nfd.sock', 6363)
    for perf in (False, True):
        rendered = cluster._nfd_config('/tmp/nfd.sock', 6363, performance_only=perf,
                                       cs_max_packets=parsed['nodes'][1]['nfd']['cs_max_packets'])
        assert 'cs_max_packets 1024 ' in rendered


@pytest.mark.parametrize('change', ['none', 'digest', 'missing-node', 'same-socket', 'same-home', 'external-nfd'])
def test_minindn_configuration_is_local_and_topology_bound(ops, minindn_deployment, change):
    parser, _ = ops
    base, config = minindn_deployment
    if change == 'digest':
        config['platform']['topology_sha256'] = 'sha256:' + '0' * 64
    elif change == 'missing-node':
        config['nodes'][1]['host'] = 'c'
    elif change == 'same-socket':
        config['nodes'][1]['nfd']['socket'] = config['nodes'][0]['nfd']['socket']
    elif change == 'same-home':
        config['actors'][-1]['credential_home'] = config['actors'][0]['credential_home']
    elif change == 'external-nfd':
        config['nodes'][1]['nfd']['mode'] = 'external'
    source = write_config(base, config)
    if change == 'none':
        result = parser.load_deployment(source)
        assert result['platform']['kind'] == 'minindn'
        assert len(result['nodes']) == 2
        assert Path(result['release']['prefix']).is_absolute()
    else:
        with pytest.raises(ValueError):
            parser.load_deployment(source)


@pytest.mark.parametrize('change', [
    {'to': 'eth0'}, {'to': 'a'}, {'from': 'not-a-node'}, {'mbps': 0}, {'mbps': True},
    {'delay_us': 100001}, {'queue_packets': 4097}, {'device': 'lo'}, {'next_mbps': 50},
])
def test_minindn_rejects_unsafe_link_before_launch(ops, minindn_deployment, change):
    parser, _ = ops
    base, config = minindn_deployment
    link = {'from': 'a', 'to': 'b', 'mbps': 20, 'delay_us': 500, 'queue_packets': 100}
    config['platform']['egress'] = [dict(link, **change)]
    with pytest.raises(parser.DeploymentConfigError, match='platform.egress'):
        parser.load_deployment(write_config(base, config))


@pytest.mark.parametrize("mode", ["learned-cost", "linear-rank"])
def test_linear_placement_weights_are_local_bounded_and_pinned(ops, minindn_deployment, mode):
    parser, _ = ops
    root, config = minindn_deployment
    request = config["requester"].setdefault("request", {})
    request.update(placement_strategy="native-observation-aware-v4", placement_score_mode=mode,
                   require_resource_evidence=True)
    for field in ("placement_calibration", "placement_weights"):
        path = root / (field + ".json")
        path.write_bytes(b"{}")
        request[field] = dict(path=path.name, sha256="sha256:" + hashlib.sha256(b"{}").hexdigest())
    weights = request["placement_weights"]
    weights["shadow"] = True
    loaded = parser.load_deployment(write_config(root, config))
    assert loaded["requester"]["request"]["placement_weights"]["path"] == str(path)
    for replacement in ({"shadow": 1}, {"sha256": "sha256:" + "0"*64}, {"extra": False}):
        request["placement_weights"] = dict(weights, **replacement)
        with pytest.raises(parser.DeploymentConfigError, match="placement_weights"):
            parser.load_deployment(write_config(root, config))
    request["placement_weights"] = weights
    path.write_bytes(b"x"*65537)
    weights["sha256"] = "sha256:" + hashlib.sha256(path.read_bytes()).hexdigest()
    with pytest.raises(parser.DeploymentConfigError, match="placement_weights"):
        parser.load_deployment(write_config(root, config))
    request["placement_score_mode"] = "request-cost"
    with pytest.raises(parser.DeploymentConfigError, match="unused weights"):
        parser.load_deployment(write_config(root, config))


def test_advice_key_stays_out_of_deployment(ops, monkeypatch, tmp_path):
    cluster = importlib.import_module("_spec217_ops.cluster")
    sentinel = uuid.uuid4().hex
    monkeypatch.setenv("OPEN_DESIGN_API_KEY", sentinel)
    state = dict(boot_id=uuid.uuid4().hex, configuration_sha256="a" * 64)
    for actor in ("requester", "provider", "nfd", "repo"):
        env = cluster._environment(tmp_path, tmp_path / "nfd.sock", actor, state)
        assert "OPEN_DESIGN_API_KEY" not in env
        assert sentinel not in json.dumps([env, state])


@pytest.mark.parametrize("advisor", ["online", "shadow"])
def test_advice_requires_independent_cpu_placement(ops, minindn_deployment, advisor):
    parser, _ = ops
    base, config = minindn_deployment
    _independent_deployment(base, config)
    request = config["requester"]["request"]
    path = base / "cal.json"
    path.write_bytes(b"{}")
    request.update(placement_strategy="native-observation-aware-v4", max_candidates=2,
                   independent_requests=True, placement_score_mode="request-cost",
                   require_resource_evidence=True, placement_advisor=advisor,
                   placement_calibration=dict(path=path.name,
                       sha256="sha256:" + hashlib.sha256(b"{}").hexdigest()))
    for row in config["actors"]:
        if row["kind"] == "provider":
            row["resources"]["gpu_devices"] = []
    assert parser.load_deployment(write_config(base, config))["requester"]["request"]["placement_advisor"] == advisor
    for field, value in [("max_candidates", 1), ("independent_requests", False),
                         ("placement_advisor", {"endpoint": "bad"}),
                         ("placement_score_mode", "network-only")]:
        changed = copy.deepcopy(config)
        changed["requester"]["request"][field] = value
        if field == "independent_requests":
            changed["requester"]["turns"] = changed["requester"]["turns"][:1]
        with pytest.raises(parser.DeploymentConfigError, match="placement_advisor"):
            parser.load_deployment(write_config(base, changed))


def test_minindn_binds_each_link_direction_once(ops, minindn_deployment):
    parser, _ = ops
    base, config = minindn_deployment
    link = {'from': 'a', 'to': 'b', 'mbps': 20, 'delay_us': 500, 'queue_packets': 100}
    reverse = dict(link, **{'from': 'b', 'to': 'a', 'mbps': 50})
    config['platform']['egress'] = [link, reverse]
    assert parser.load_deployment(write_config(base, config))['platform']['egress'] == [link, reverse]
    config['platform']['egress'].append(link)
    with pytest.raises(parser.DeploymentConfigError, match='unique direct link'):
        parser.load_deployment(write_config(base, config))


def test_minindn_uses_shared_native_translation(ops, minindn_deployment):
    parser, _ = ops
    base, config = minindn_deployment
    module = importlib.import_module('_spec217_ops.cluster')
    config = parser.load_deployment(write_config(base, config))
    directory = base / 'rendered'
    directory.mkdir()
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    for actor in config['actors']:
        if actor['kind'] == 'provider':
            continue  # Provider key-map fixtures below cover their maintained translation.
        argv, env = module._native_launch(config, actor, directory, state)
        node = next(node for node in config['nodes'] if node['id'] == actor['node'])
        assert Path(argv[0]).parent == Path(config['release']['prefix']) / 'bin'
        assert env['NDN_CLIENT_TRANSPORT'] == 'unix://' + node['nfd']['socket']
        assert env['NDN_LOG'] == '*=NONE'
        assert 'PYTHONPATH' not in env


def test_minindn_warmup_uses_new_request_state_and_the_same_model(ops, minindn_deployment):
    parser, _ = ops
    base, raw = minindn_deployment
    config = parser.load_deployment(write_config(base, raw))
    actor = next(actor for actor in config['actors'] if actor['kind'] == 'requester')
    requester = config['requester']
    requester['conversation'] = {
        'journal': {'state_root': str(base / 'measured-journal')},
        'turn': {'mode': 'FULL_CONTEXT', 'conversation_id': 'measured-conversation'},
    }
    first = requester['turns'][0]
    options = {'generation_id': 'measured-generation', 'maxNewTokens': 32}
    Path(first['options_file']).write_text(json.dumps(options), encoding='utf-8')
    measured = copy.deepcopy(requester)
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    module = importlib.import_module('_spec217_ops.cluster')

    warm_actor, argv, env = module._warmup_requester_launch(config, actor, base / 'evidence', state)
    warm = json.loads(Path(argv[2]).read_text(encoding='utf-8'))
    warm_turn = warm['turns'][0]
    warm_options = json.loads(Path(warm_turn['options_file']).read_text(encoding='utf-8'))

    assert requester == measured
    assert warm_actor['id'] == env['NDNSF_DEPLOYMENT_ACTOR_ID'] == 'requester-warmup'
    assert warm_actor['node'] == actor['node'] and warm_actor['identity'] == actor['identity']
    assert warm['model_input'] == requester['model_input']
    assert len(warm['turns']) == 1 and warm_turn['input_file'] == first['input_file']
    assert warm_turn['output_file'] != first['output_file']
    assert warm_options['maxNewTokens'] == 32 and 'generation_id' not in warm_options
    assert warm_options['generationId'] != options['generation_id']
    assert warm['conversation']['turn']['conversation_id'] != 'measured-conversation'
    assert warm['conversation']['journal'] != requester['conversation']['journal']


def test_minindn_warmup_rejects_missing_fixed_placement_before_launch(ops, minindn_deployment):
    base, config = minindn_deployment
    module = importlib.import_module('_spec217_ops.cluster')
    with pytest.raises(module.ClusterError, match='warmup requires a fresh fixed-placement'):
        module.run_cluster('up', write_config(base, config), warmup_first_turn=True)
    assert not (base / 'state_root').exists()


def test_performance_only_excludes_diagnostic_capture(ops, minindn_deployment, monkeypatch):
    parser, _ = ops
    base, raw = minindn_deployment
    config = parser.load_deployment(write_config(base, raw))
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setenv('NDNSF_BENCHMARK_UNDER_GDB', '1')
    monkeypatch.setenv('NDNSF_NFD_DEBUG', '1')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64, performance_only=True)
    provider = next(actor for actor in config['actors'] if actor['kind'] == 'provider')
    directory = base / 'evidence'
    directory.mkdir(exist_ok=True)
    provider['parameters'].update({
        'statistics-file': str(directory / 'unused-provider.jsonl'),
        'grant-authority-public-key': str(base / 'authority.pub'),
        'recipient-key-map': str(base / 'recipients.json'),
    })
    monkeypatch.setattr(cluster, 'provider_recipient_map',
                        lambda path, identity: {identity: str(base / 'recipient.key')})
    argv, env = cluster._native_launch(config, provider, directory, state)
    assert '--statistics-file' not in argv
    assert env['NDN_LOG'] == '*=NONE'
    assert env['NDNSF_DI_PERFORMANCE_ONLY'] == '1'
    assert 'NDNSF_BENCHMARK_UNDER_GDB' not in env
    assert 'NDNSF_DI_RUNTIME_TIMING' not in env
    assert 'log { default_level NONE }' in cluster._nfd_config('/tmp/perf-nfd.sock', 6363,
                                                               performance_only=True)
    actor = next(actor for actor in config['actors'] if actor['kind'] == 'requester')
    requester = config['requester']
    requester['statistics_file'] = str(directory / 'unused-requester.jsonl')
    requester['oracle'] = {'tensor': 'unused'}
    requester['turns'][0]['checkpoint_output_file'] = str(directory / 'unused-checkpoint.json')
    argv, _ = cluster._native_launch(config, actor, directory, state)
    native = json.loads(Path(argv[2]).read_text(encoding='utf-8'))
    assert 'statistics_file' not in native and 'oracle' not in native
    assert 'checkpoint_output_file' not in native['turns'][0]
    assert 'checkpoint_output_file' in requester['turns'][0]
    with pytest.raises(cluster.ClusterError, match='without debug or timing'):
        cluster.run_cluster('up', write_config(base, raw), timing=True, performance_only=True)


def test_minindn_cleanup_rejects_foreign_operation_binding(ops, tmp_path):
    module = importlib.import_module('_spec217_ops.minindn')
    cluster = module.cluster
    root = tmp_path / 'operation'
    cluster._private_directory(root)
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64,
                 facility=dict(hosts=[], launches=[dict(id='namespace.a', expected_exe='/bin/bash',
                     bindings={})], cleanup=[]))
    assert module.close_facility(state, root) is False
    assert state['facility']['status'] == 'UNKNOWN'
    assert state['facility']['cleanup'][0]['status'] == 'UNKNOWN'


def test_minindn_capture_retries_transient_proc_read(ops, tmp_path, monkeypatch):
    module = importlib.import_module('_spec217_ops.minindn')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    root = tmp_path / 'capture'
    module.cluster._private_directory(root)
    facility = module.MiniNdnFacility(dict(nodes=[]), root, state, time.monotonic() + 5)
    env = module.cluster._environment(root, '/unused.sock', 'namespace.test', state)
    with local_management_child(env) as child:
        actual = module.process_identity
        calls = 0
        def transient(pid):
            nonlocal calls
            calls += 1
            if calls == 1:
                raise FileNotFoundError('controlled exec read race')
            return actual(pid)
        monkeypatch.setattr(module, 'process_identity', transient)
        row = dict(id='namespace.test', expected_exe=str(Path(sys.executable).resolve()),
                   bindings={key: env[key] for key in (
                       'NDNSF_DEPLOYMENT_ACTOR_ID', 'NDNSF_DEPLOYMENT_BOOT_ID',
                       'NDNSF_DEPLOYMENT_CONFIG_SHA256')})
        facility._capture(row, child)
        assert calls >= 2 and row['proof']['pid'] == child.pid
        assert row['network_namespace'] == os.readlink('/proc/' + str(child.pid) + '/ns/net')


def test_minindn_cleanup_preserves_first_forced_termination(ops, tmp_path):
    module = importlib.import_module('_spec217_ops.minindn')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    root = tmp_path / 'cleanup'
    module.cluster._private_directory(root)
    env = module.cluster._environment(root, '/unused.sock', 'namespace.test', state)
    with local_management_child(env) as child:
        proof = module.process_identity(child.pid)
        state['facility'] = dict(hosts=[], cleanup=[], launches=[dict(
            id='namespace.test', expected_exe=proof['exe'], bindings=proof['bindings'], proof=proof,
            termination=dict(forced=True, reaped=True, exitCode=-9))])
        assert module.close_facility(state, root)
        first = state['facility']['cleanup'][0]
        assert first['forced'] is True and first['reaped'] is True
        # A second no-survivor observation must retain the first intervention.
        assert module.close_facility(state, root)
        assert state['facility']['cleanup'][0]['forced'] is True


def test_minindn_repeated_cleanup_does_not_stop_closed_network(ops, tmp_path):
    from types import SimpleNamespace
    module = importlib.import_module('_spec217_ops.minindn')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    root = tmp_path / 'cleanup'
    module.cluster._private_directory(root)
    env = module.cluster._environment(root, '/unused.sock', 'namespace.test', state)
    stops = []

    def stop():
        stops.append(True)
        if len(stops) > 1:
            raise RuntimeError('network links already deleted')

    network = SimpleNamespace(stop=stop)
    with local_management_child(env) as child:
        proof = module.process_identity(child.pid)
        state['facility'] = dict(hosts=[], cleanup=[], launches=[dict(
            id='namespace.test', expected_exe=proof['exe'], bindings=proof['bindings'],
            proof=proof)])
        assert module.close_facility(state, root, network)
        assert module.close_facility(state, root, network)
        assert len(stops) == 1
        assert state['facility']['status'] == 'STOPPED'
        assert state['facility']['cleanup'][0]['status'] == 'ZERO'
        assert not state['facility']['cleanup'][0].get('forced')


def test_minindn_multihop_routes_use_first_hop_port_and_reuse_faces(ops, tmp_path, monkeypatch):
    from types import SimpleNamespace
    module = importlib.import_module('_spec217_ops.minindn')
    nodes = [dict(id=name, host=name, nfd=dict(socket='/unused-' + name, port=port))
             for name, port in [('a', 6363), ('b', 6364), ('c', 6365)]]
    config = dict(nodes=nodes, platform=dict(kind='minindn'),
                  actors=[dict(node='c', identity='/provider/c', external=False)],
                  network=dict(group='/provider', routes=[]))
    root = tmp_path / 'routes'
    module.cluster._private_directory(root)
    facility = module.MiniNdnFacility(config, root,
        dict(boot_id='a' * 32, configuration_sha256='b' * 64), time.monotonic() + 20)
    interfaces = {name: [] for name in ['a', 'b', 'c']}
    for left, right, address_left, address_right in [
            ('a', 'b', '10.0.0.1', '10.0.0.2'), ('b', 'c', '10.0.0.5', '10.0.0.6')]:
        first = SimpleNamespace(node=SimpleNamespace(name=left), IP=lambda ip=address_left: ip,
                                params=dict(delay='5ms'))
        second = SimpleNamespace(node=SimpleNamespace(name=right), IP=lambda ip=address_right: ip,
                                 params=dict(delay='5ms'))
        first.link = second.link = SimpleNamespace(intf1=first, intf2=second)
        interfaces[left].append(first)
        interfaces[right].append(second)
    facility.hosts = {name: SimpleNamespace(intfList=lambda name=name: interfaces[name])
                      for name in interfaces}
    calls = []
    class Child:
        returncode = 0
        def communicate(self, **kwargs):
            return b'face-created id=261\n', None
        def poll(self):
            return 0
        def wait(self):
            return 0
    def launch(source):
        def run(argv, **kwargs):
            calls.append((source, argv))
            return Child()
        return run
    monkeypatch.setattr(facility, 'launcher', launch)
    facility.routes(root, lambda: None)
    faces = [argv for source, argv in calls if source == 'a' and argv[1:3] == ['face', 'create']]
    assert faces == [['nfdc', 'face', 'create', 'udp://10.0.0.2:6364', 'persistency', 'permanent']]
    routes = [argv for source, argv in calls if source == 'a' and argv[1:3] == ['route', 'add']]
    assert any(argv[3:5] == ['/provider/c', '261'] for argv in routes)
    assert any(argv[3:5] == ['/provider/c/KEY', '261'] for argv in routes)
    assert all(('capture' in argv) == (argv[3] != '/provider') for argv in routes)


@pytest.mark.parametrize('group_disappears', [True, False])
def test_stop_owned_reaudits_transient_proc_gap_without_signalling_it(ops, monkeypatch, group_disappears):
    module = importlib.import_module('_spec217_ops.processes')
    proof = {'pid': 12345, 'state': 'S'}
    clock = [0.0]
    signals = []
    scans = []
    audit = module._group_members

    def scan(_):
        scans.append(None)
        if len(scans) == 1:
            return [proof]
        return audit(proof)

    def probe(pid, sig):
        assert (pid, sig) == (proof['pid'], 0)
        if group_disappears and len(scans) > 2:
            raise ProcessLookupError

    monkeypatch.setattr(module, '_group_members', scan)
    monkeypatch.setattr(module, 'owned_state', lambda _: 'RUNNING')
    monkeypatch.setattr(module.Path, 'iterdir', lambda _: iter(()))
    monkeypatch.setattr(module.os, 'waitpid', lambda *_: (0, 0))
    monkeypatch.setattr(module.os, 'kill', lambda pid, sig: signals.append((pid, sig)))
    monkeypatch.setattr(module.os, 'killpg', probe)
    monkeypatch.setattr(module.time, 'monotonic', lambda: clock[0])
    monkeypatch.setattr(module.time, 'sleep', lambda elapsed: clock.__setitem__(0, clock[0] + elapsed))
    result = module.stop_owned(proof, term_seconds=0.1, kill_seconds=0.1)
    assert signals == [(proof['pid'], signal.SIGTERM)]
    assert len(scans) >= 3
    assert not result['forced']
    assert result['status'] == ('ZERO' if group_disappears else 'UNKNOWN')


def test_closed_minindn_does_not_reaudit_a_reused_namespace_inode(ops, tmp_path):
    module = importlib.import_module('_spec217_ops.minindn')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    root = tmp_path / 'closed-facility'
    module.cluster._private_directory(root)
    env = module.cluster._environment(root, '/unused.sock', 'namespace.test', state)
    with local_management_child(env) as child:
        proof = module.process_identity(child.pid)
        assert module.stop_owned(proof)['status'] == 'ZERO'
        # Model the observed Linux inode reuse across completed topologies:
        # the historical number now identifies a live unrelated namespace.
        reused = os.readlink('/proc/self/ns/net')
        state['facility'] = dict(status='STOPPED', hosts=[], failure=None,
            namespace_survivors=[], remaining_interfaces=[],
            cleanup=[dict(id='namespace.test', status='ZERO', forced=False)],
            launches=[dict(id='namespace.test', expected_exe=proof['exe'],
                           bindings=proof['bindings'], proof=proof, network_namespace=reused)])
        assert module.close_facility(state, root)
        assert state['facility']['status'] == 'STOPPED'
        assert state['facility']['namespace_survivors'] == []


@contextlib.contextmanager
def local_management_child(env, ignore_term=False):
    setup = "import signal; signal.signal(signal.SIGTERM, signal.SIG_IGN); " if ignore_term else ""
    child = subprocess.Popen([sys.executable, '-c',
        setup + "import os,time; os.write(1,b'R'); time.sleep(60)"], env=env,
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        start_new_session=True)
    try:
        assert select.select([child.stdout], [], [], 5)[0]
        assert child.stdout.read(1) == b'R'
        yield child
    finally:
        try:
            os.killpg(child.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        child.wait(timeout=5)
        child.stdout.close()


@contextlib.contextmanager
def management_operation(ops, deployment, ignore_term=False):
    """Persist a real child ownership record; no simulated native inference."""
    parser, _ = ops
    base, config = deployment
    path = write_config(base, config)
    normalized = parser.load_deployment(path)
    cluster = importlib.import_module('_spec217_ops.cluster')
    _, root = cluster._locator(path)
    cluster._private_directory(root)
    evidence = base / 'evidence_root' / uuid.uuid4().hex
    cluster._private_directory(evidence)
    state = {'schema': 'ndnsf-di-host-operation-v1', 'deployment_id': config['deployment_id'],
             'boot_id': uuid.uuid4().hex, 'status': 'COMPLETE', 'launches': [],
             'configuration_sha256': hashlib.sha256(json.dumps(normalized, sort_keys=True,
                 separators=(',', ':')).encode()).hexdigest(),
             'evidence_root': str(evidence)}
    env = cluster._environment(base, base / 'nfd.sock', 'p1', state)
    with local_management_child(env, ignore_term) as child:
        proof = cluster.process_identity(child.pid)
        row = {'id': 'p1', 'kind': 'provider', 'proof': proof,
               'expected_exe': proof['exe'], 'bindings': proof['bindings'],
               'log': str(evidence / 'p1.log')}
        state['launches'] = [row]
        cluster.write_json(root / 'state.json', state)
        yield cluster, path, root, state, child


def test_cluster_status_absent_does_not_create_state(ops, deployment):
    _, cli = ops
    base, config = deployment
    path = write_config(base, config)
    assert cli.main(['cluster', 'status', '--config', str(path)]) == 0
    assert not (base / 'state_root').exists()


def test_cluster_creates_every_private_directory_with_group_writable_umask(ops, tmp_path):
    cluster = importlib.import_module('_spec217_ops.cluster')
    target = tmp_path / 'state' / 'deployment' / 'boot'
    previous = os.umask(0o002)
    try:
        cluster._private_directory(target)
    finally:
        os.umask(previous)
    for path in (target, target.parent, target.parent.parent):
        assert path.stat().st_mode & 0o777 == 0o700


def test_native_launch_creates_requester_outputs_as_private_directories(ops, deployment):
    parser, _ = ops
    base, config = deployment
    frozen = parser.load_deployment(write_config(base, config))
    requester = next(actor for actor in frozen['actors'] if actor['kind'] == 'requester')
    work = base / 'work'
    output = work / 'outputs' / 'turn-0.json'
    checkpoint = work / 'checkpoints' / 'conversation.json'
    frozen['requester']['turns'][0]['output_file'] = str(output)
    frozen['requester']['conversation'] = {'checkpoint_output_file': str(checkpoint)}
    directory = base / 'rendered'
    directory.mkdir()
    module = importlib.import_module('_spec217_ops.cluster')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    # A group-writable umask must not loosen the private operation directories the
    # native requester is handed for its output and conversation checkpoint.
    previous = os.umask(0o002)
    try:
        module._native_launch(frozen, requester, directory, state)
    finally:
        os.umask(previous)
    for path in (work, work / 'outputs', work / 'checkpoints'):
        assert path.is_dir()
        assert path.stat().st_mode & 0o777 == 0o700


def test_native_launch_rejects_public_requester_output_directory(ops, deployment):
    parser, _ = ops
    base, config = deployment
    frozen = parser.load_deployment(write_config(base, config))
    requester = next(actor for actor in frozen['actors'] if actor['kind'] == 'requester')
    output = base / 'work' / 'outputs' / 'turn-0.json'
    frozen['requester']['turns'][0]['output_file'] = str(output)
    # Isolate the output mode check even when the shell uses a group-writable umask.
    output.parent.parent.mkdir(mode=0o700)
    output.parent.mkdir()
    output.parent.chmod(0o755)
    directory = base / 'rendered'
    directory.mkdir()
    module = importlib.import_module('_spec217_ops.cluster')
    with pytest.raises(module.ClusterError, match='owned and mode 0700'):
        module._native_launch(frozen, requester, directory,
                              dict(boot_id='a' * 32, configuration_sha256='b' * 64))


def test_cluster_rejects_writable_ancestor_before_creating_children(ops, tmp_path):
    cluster = importlib.import_module('_spec217_ops.cluster')
    parent = tmp_path / 'unsafe'
    parent.mkdir(mode=0o700)
    parent.chmod(0o777)
    try:
        with pytest.raises(cluster.ClusterError, match='untrusted ancestor'):
            cluster._private_directory(parent / 'state' / 'deployment')
        assert not (parent / 'state').exists()
    finally:
        parent.chmod(0o700)


def test_cluster_repeat_up_never_resubmits_or_preflights_active_services(ops, deployment, monkeypatch):
    with management_operation(ops, deployment) as (cluster, path, _, _, child):
        def forbidden(*args, **kwargs):
            raise AssertionError('repeat up launched or preflighted another operation')
        monkeypatch.setattr(cluster, '_host_preflight', forbidden)
        monkeypatch.setattr(cluster.subprocess, 'run', forbidden)
        assert cluster.run_cluster('up', path)['status'] == 'COMPLETE'
        assert child.poll() is None


@pytest.mark.parametrize('reverse_actors', (False, True))
@pytest.mark.parametrize('controller_failure', (False, True, 'path-call', 'path-call-deep'))
@pytest.mark.parametrize('debug', (False, True))
def test_controller_readiness_precedes_dependent_launches(
        ops, deployment, monkeypatch, reverse_actors, controller_failure, debug):
    # Exercise management ordering only; these controlled stubs are not native readiness evidence.
    parser, _ = ops
    base, config = deployment
    config['nodes'][0]['nfd']['mode'] = 'external'
    requester = next(a for a in config['actors'] if a['kind'] == 'requester')
    requester['external'] = True
    for key in ('node', 'credential_home', 'resources'):
        del requester[key]
    config['requester'] = {}
    if reverse_actors:
        config['actors'].reverse()
    source = write_config(base, config)
    cluster = importlib.import_module('_spec217_ops.cluster')
    root = base / 'state_root/deployment-test'
    spawned = []
    released = False
    controller_polls = 0
    repo_polls = 0
    group_verified = False

    class Child:
        def poll(self):
            return None

    def spawn(state, directory, actor_id, kind, argv, env, guard):
        guard()
        assert group_verified, 'role spawned before group forwarding validation'
        assert kind == 'controller' or released, 'dependent spawned before Controller readiness'
        assert kind != 'provider' or repo_polls == 2, 'Provider started before Repo readiness'
        spawned.append(kind)
        row = {'id': actor_id, 'kind': kind, 'proof': {'pid': 0}}
        state['launches'].append(row)
        return Child(), row

    def ready(row, actor, state):
        nonlocal released, controller_polls, repo_polls
        if actor['kind'] != 'controller':
            assert released
            if actor['kind'] == 'repo':
                repo_polls += 1
                return repo_polls == 2
            return True
        assert spawned == ['controller']
        controller_polls += 1
        if controller_polls == 1:
            return False
        if controller_failure == 'path-call':
            unexpected = Path('/controlled-management-error')
            unexpected()
        if controller_failure == 'path-call-deep':
            def fail_at_origin():
                unexpected = Path('/controlled-management-error')
                unexpected()

            def call_deeper(depth):
                if depth:
                    call_deeper(depth - 1)
                else:
                    fail_at_origin()

            call_deeper(12)
        if controller_failure:
            raise cluster.ClusterError('CONTROLLER_READINESS_REJECTED')
        released = True
        return True

    def close(state, directory):
        state['status'] = 'STOPPED'
        return state

    monkeypatch.setattr(cluster, '_host_preflight', lambda _: None)
    monkeypatch.setattr(cluster, '_inspect_trust_resources', lambda *_: {})
    monkeypatch.setattr(cluster, '_check_budget', lambda _: 0)
    monkeypatch.setattr(cluster, '_native_launch', lambda *args: (['controlled-stub'], {}))
    monkeypatch.setattr(cluster, '_spawn', spawn)
    monkeypatch.setattr(cluster, '_ready', ready)
    monkeypatch.setattr(cluster, '_close', close)
    monkeypatch.setattr(cluster, '_snapshot', lambda state, *args: state)
    monkeypatch.setattr(cluster.shutil, 'which', lambda _: '/usr/bin/true')
    def run(argv, **kwargs):
        nonlocal group_verified
        assert argv[-2:] != ['status', 'report'], 'readiness must not cache strategy/list'
        output = b''
        if argv[-2:] == ['strategy', 'list']:
            output = ('prefix=' + config['network']['group'] +
                      ' strategy=/localhost/nfd/strategy/multicast/v=5\n').encode()
            group_verified = True
        return subprocess.CompletedProcess(argv, 0, stdout=output, stderr=b'')
    monkeypatch.setattr(cluster.subprocess, 'run', run)
    monkeypatch.setattr(cluster.time, 'sleep', lambda _: None)
    result = cluster._up(source, root, 5, debug)
    assert result['diagnostic_logging'] is debug
    if controller_failure:
        if controller_failure in ('path-call', 'path-call-deep'):
            assert result['failure'] == "'PosixPath' object is not callable"
            boundary = result['failure_boundary']
            assert boundary['type'] == 'TypeError'
            assert 0 < len(boundary['frames']) <= 8
            origin = 'fail_at_origin' if controller_failure == 'path-call-deep' else 'ready'
            assert boundary['frames'][-1]['function'] == origin
            if controller_failure == 'path-call-deep':
                assert len(boundary['frames']) == 8
            assert boundary['frames'][-1]['line'] > 0
            persisted = json.loads((Path(result['evidence_root']) / 'operation.json').read_text())
            assert persisted['failure_boundary'] == boundary
        else:
            assert result['failure'] == 'CONTROLLER_READINESS_REJECTED'
        assert result['status'] == 'STOPPED'
        assert spawned == ['controller']
    else:
        assert result['status'] == 'EXTERNAL_UNVERIFIED'
        assert spawned[0] == 'controller'
        assert sorted(spawned[1:]) == ['artifact-authority', 'provider', 'provider', 'repo']
    assert controller_polls == 2


@pytest.mark.parametrize('stop_after_timeout', [False, True])
def test_forwarder_status_timeout_obeys_readiness_guard(ops, tmp_path, monkeypatch,
                                                       stop_after_timeout):
    cluster = importlib.import_module('_spec217_ops.cluster')
    node = {'id': 'forwarder', 'nfd': {'mode': 'external', 'socket': '/isolated/nfd.sock'}}
    state = {'boot_id': 'test', 'configuration_sha256': 'test'}
    probes = []
    configured = []
    guards = []

    def run(argv, **kwargs):
        assert argv[1:] == ['status', 'show']
        assert 0 < kwargs['timeout'] <= 5
        probes.append(argv)
        if len(probes) == 1:
            raise subprocess.TimeoutExpired(argv, kwargs['timeout'])
        return subprocess.CompletedProcess(argv, 0, stdout=b'ready\n')

    def guard():
        guards.append(True)
        if stop_after_timeout and probes:
            raise cluster.ClusterError('owned forwarder exited or deadline exhausted')

    monkeypatch.setattr(cluster.subprocess, 'run', run)
    monkeypatch.setattr(cluster.shutil, 'which', lambda _: '/usr/bin/nfdc')
    monkeypatch.setattr(cluster.time, 'sleep', lambda _: None)
    monkeypatch.setattr(cluster, '_configure_group_strategy', lambda *args, **kwargs:
                        configured.append(kwargs['node']))
    root = tmp_path / 'work'
    cluster._private_directory(root)
    directory = tmp_path / 'output'
    directory.mkdir(mode=0o700)

    def start():
        cluster._start_forwarder({}, node, state, root, directory, [],
                                 time.monotonic() + 10, guard,
                                 lambda *_: pytest.fail('spawned an external forwarder'))

    if stop_after_timeout:
        with pytest.raises(cluster.ClusterError, match='owned forwarder exited'):
            start()
        assert len(probes) == 1
        assert not (directory / 'nfd-status.txt').exists()
        assert configured == []
    else:
        start()
        assert len(probes) == 2
        assert (directory / 'nfd-status.txt').read_bytes() == b'ready\n'
        assert configured == [node]
    assert len(guards) == 2


@pytest.mark.parametrize('mode', ('managed', 'external'))
@pytest.mark.parametrize('case', ('valid', 'command-failure', 'best-route', 'specific-override',
                                  'malformed'))
def test_group_forwarding_is_verified_and_external_nfd_is_never_mutated(
        ops, tmp_path, monkeypatch, mode, case):
    import time

    cluster = importlib.import_module('_spec217_ops.cluster')
    calls = []
    config = {'network': {'group': '/test/group'}, 'nodes': [{'nfd': {'mode': mode}}]}
    output = 'prefix=/test/group strategy=/localhost/nfd/strategy/multicast/v=5\n'
    if case == 'best-route':
        output = 'prefix=/ strategy=/localhost/nfd/strategy/best-route/v=5\n'
    if case == 'specific-override':
        output += 'prefix=/test/group/v=3 strategy=/localhost/nfd/strategy/best-route/v=5\n'
    if case == 'malformed':
        output = 'not a strategy dataset\n'

    def run(argv, **kwargs):
        calls.append(argv[1:])
        assert kwargs['timeout'] <= 5
        rc = 1 if case == 'command-failure' else 0
        return subprocess.CompletedProcess(argv, rc,
                                           stdout=output.encode(), stderr=b'')

    monkeypatch.setattr(cluster.subprocess, 'run', run)
    guards = []
    def guard():
        guards.append(True)
    if case == 'valid':
        cluster._configure_group_strategy('nfdc', {}, config, tmp_path,
                                          time.monotonic() + 10, guard)
    else:
        with pytest.raises(cluster.ClusterError, match='NFD_GROUP_'):
            cluster._configure_group_strategy('nfdc', {}, config, tmp_path,
                                              time.monotonic() + 10, guard)
    if mode == 'external':
        assert calls == [['strategy', 'list']]
    else:
        assert calls[0] == ['strategy', 'set', 'prefix', '/test/group',
                            'strategy', '/localhost/nfd/strategy/multicast']
        assert len(calls) == (1 if case == 'command-failure' else 2)
    assert len(guards) == 2 * len(calls)
    receipt = json.loads((tmp_path / 'group-forwarding.json').read_text())
    assert len(receipt['commands']) == len(calls)


def test_cluster_down_works_after_runtime_inputs_disappear_and_retains_data(ops, deployment):
    with management_operation(ops, deployment) as (cluster, path, root, state, _):
        base, _ = deployment
        (base / 'plan.json').unlink()
        (base / 'release/bin/di-native-provider').unlink()
        retained = base / 'repo_root/retained.data'
        retained.parent.mkdir()
        retained.write_bytes(b'original Data fixture')
        result = cluster.run_cluster('down', path)
        assert result['status'] == 'STOPPED'
        assert result['cleanup'][0]['status'] == 'ZERO'
        assert result['cleanup'][0]['exitCode'] == -signal.SIGTERM
        assert retained.read_bytes() == b'original Data fixture'
        assert (root / 'state.json').is_file()
        assert (Path(state['evidence_root']) / 'operation.json').is_file()


def test_cluster_interrupted_owner_is_unknown_and_never_resubmits(ops, deployment):
    with management_operation(ops, deployment) as (cluster, path, root, state, child):
        state.update(status='REQUEST_RUNNING', manager=cluster.process_identity(os.getpid()))
        cluster.write_json(root / 'state.json', state)
        # A still-live PID without the held operation lock is not an active up.
        assert cluster.run_cluster('status', path)['status'] == 'UNKNOWN'
        assert cluster.run_cluster('up', path)['status'] == 'UNKNOWN'
        assert child.poll() is None


@pytest.mark.parametrize('completion,observation', [
    ('RUNNING', 'known-exit'), ('RUNNING', 'missing-exit'), ('RUNNING', 'unknown-cleanup'),
    ('EXITED', 'known-exit'), ('INTERRUPTED', 'known-exit'),
])
def test_cluster_closeout_records_interrupted_requester_without_inventing_exit(
        ops, deployment, monkeypatch, completion, observation):
    with management_operation(ops, deployment) as (cluster, path, root, state, child):
        state['launches'][0]['kind'] = 'requester'
        state.update(status='REQUEST_RUNNING', manager=cluster.process_identity(os.getpid()),
                     failure='FIRST_RECORDED_FAILURE',
                     failure_boundary={'type': 'FixtureError', 'frames': []})
        # Synthetic prior measurements test preservation, not inference performance.
        state['requester'] = {'completion': completion,
                              'exit_code': 0 if completion == 'EXITED' else None,
                              'active_wall_seconds': 0.125, 'wall_seconds': 0.25,
                              'started_unix_seconds': time.time(), 'oracle': 'NOT_RUN'}
        prior = copy.deepcopy(state['requester'])
        cluster.write_json(root / 'state.json', state)
        stop = cluster.stop_owned

        def observe(proof):
            if observation == 'unknown-cleanup':
                return {'status': 'UNKNOWN', 'error': 'injected ownership observation gap'}
            result = stop(proof)
            if observation == 'missing-exit':
                result.pop('exitCode', None)
                result.pop('reaped', None)
            return result

        monkeypatch.setattr(cluster, 'stop_owned', observe)
        result = cluster.run_cluster('down', path)
        expected = 'UNKNOWN' if observation == 'unknown-cleanup' else 'STOPPED'
        assert result['status'] == expected
        assert result['failure'] == 'FIRST_RECORDED_FAILURE'
        requester = result['requester']
        if completion == 'RUNNING':
            assert requester['completion'] == 'INTERRUPTED'
            assert requester['cleanup'] == result['cleanup'][0]
            assert requester['exit_code'] == (
                -signal.SIGTERM if observation == 'known-exit' else None)
            for key, value in prior.items():
                if key not in ('completion', 'exit_code'):
                    assert requester[key] == value
        else:
            assert requester == prior
        frozen = copy.deepcopy(requester)
        repeated = cluster.run_cluster('down', path)
        assert repeated['status'] == expected and repeated['requester'] == frozen
        assert repeated['failure'] == 'FIRST_RECORDED_FAILURE'
        saved = json.loads((root / 'state.json').read_text())
        assert saved['requester'] == frozen
        assert saved['failure_boundary'] == {'type': 'FixtureError', 'frames': []}
        if observation == 'unknown-cleanup':
            assert child.poll() is None


def test_cluster_cannot_adopt_a_different_boots_valid_process_proof(ops, deployment):
    with management_operation(ops, deployment) as (cluster, path, root, state, owned):
        other_state = dict(state, boot_id=uuid.uuid4().hex)
        env = cluster._environment(deployment[0], deployment[0] / 'nfd.sock', 'p1', other_state)
        with local_management_child(env) as external:
            proof = cluster.process_identity(external.pid)
            state['launches'][0].update(proof=proof, bindings=proof['bindings'])
            cluster.write_json(root / 'state.json', state)
            assert cluster.run_cluster('down', path)['status'] == 'UNKNOWN'
            assert owned.poll() is None
            assert external.poll() is None


def test_repeated_down_preserves_forced_exit_evidence_and_current_unknown(
        ops, deployment, monkeypatch):
    with management_operation(ops, deployment, ignore_term=True) as (
            cluster, path, root, state, child):
        stop = cluster.stop_owned
        monkeypatch.setattr(cluster, 'stop_owned',
                            lambda proof: stop(proof, term_seconds=0, kill_seconds=1))
        first = cluster.run_cluster('down', path)
        assert first['status'] == 'STOPPED'
        assert first['cleanup'][0]['forced'] is True
        assert first['cleanup'][0]['exitCode'] == -signal.SIGKILL
        assert first['cleanup'][0]['reaped'] is True
        writes = []
        publish = cluster.write_json

        def observed_write(target, value):
            if target == root / 'state.json' and value['status'] == 'STOPPING':
                writes.append(copy.deepcopy(value['cleanup']))
            publish(target, value)

        monkeypatch.setattr(cluster, 'write_json', observed_write)
        for _ in range(2):
            repeated = cluster.run_cluster('down', path)
            assert repeated['status'] == 'STOPPED'
            assert repeated['cleanup'][0]['forced'] is True
            assert repeated['cleanup'][0]['exitCode'] == -signal.SIGKILL
            assert repeated['cleanup'][0]['reaped'] is True
            saved = json.loads((Path(state['evidence_root']) / 'operation.json').read_text())
            assert saved['cleanup'] == repeated['cleanup']
        monkeypatch.setattr(cluster, 'stop_owned',
                            lambda _: {'status': 'UNKNOWN', 'error': 'controlled audit failure'})
        uncertain = cluster.run_cluster('down', path)
        assert uncertain['status'] == 'UNKNOWN'
        assert uncertain['cleanup'][0]['status'] == 'UNKNOWN'
        assert uncertain['cleanup'][0]['forced'] is True
        assert uncertain['cleanup'][0]['exitCode'] == -signal.SIGKILL
        assert writes and all(rows and rows[0]['forced'] is True for rows in writes)


def test_cluster_recovers_only_its_exact_interrupted_launch(ops, deployment):
    with management_operation(ops, deployment) as (cluster, path, root, state, _):
        del state['launches'][0]['proof']
        state['status'] = 'STARTING'
        cluster.write_json(root / 'state.json', state)
        result = cluster.run_cluster('down', path)
        assert result['status'] == 'STOPPED'
        assert result['cleanup'][0]['status'] == 'ZERO'


def test_cluster_rejects_nonprivate_operation_directory(ops, deployment):
    with management_operation(ops, deployment) as (cluster, path, root, _, child):
        root.chmod(0o755)
        try:
            with pytest.raises(cluster.ClusterError, match='mode 0700'):
                cluster.run_cluster('down', path)
            assert child.poll() is None
        finally:
            root.chmod(0o700)


def test_cluster_ready_record_is_bound_to_the_real_child_boot_and_name(ops, deployment):
    with management_operation(ops, deployment) as (cluster, _, _, state, child):
        row = state['launches'][0]
        actor = {'id': 'p1', 'kind': 'provider', 'identity': '/test/p1'}
        record = {'event': 'NDNSF_DEPLOYMENT_READY', 'actor_id': 'p1',
                  'boot_id': state['boot_id'], 'config_sha256': state['configuration_sha256'],
                  'identity': '/8=test/8=p1', 'native_boot_id': 'native-fixture', 'pid': child.pid}
        Path(row['log']).write_text(json.dumps(record) + '\n')
        assert cluster._ready(row, actor, state)
        for key, value in [('boot_id', 'stale'), ('pid', child.pid + 1),
                           ('config_sha256', '0' * 64), ('identity', '/other/p1')]:
            Path(row['log']).write_text(json.dumps(dict(record, **{key: value})) + '\n')
            assert not cluster._ready(row, actor, state)


@pytest.mark.parametrize('backend,gpu', [
    ('gguf-strata-folder-cuda', True), ('gguf-llama-folder-cuda', True),
    ('gguf-llama-folder-cpu', False),
])
def test_gguf_compute_benchmark_preserves_provider_backend(ops, deployment, backend, gpu):
    parser, _ = ops
    root, config = deployment
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({'/test/p1': 'key.pem'}))
    (root / 'suite').mkdir()
    (root / 'suite/suite.json').write_bytes(b'{}')
    (root / 'measurements').mkdir(mode=0o700)
    provider = config['actors'][-1]
    node = next(n for n in config['nodes'] if n['id'] == provider['node'])
    provider['parameters'] = {
        'selection-provisioned': True, 'selection-offer-key-file': 'key.pem',
        'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json',
        'offer-backend': backend, 'compute-benchmark': 'suite',
        'compute-benchmark-store': 'measurements',
        'compute-benchmark-digest': 'sha256:' + hashlib.sha256(b'{}').hexdigest()}
    if backend == 'gguf-strata-folder-cuda':
        (root / 'strata-cache').mkdir()
        provider['parameters']['gguf-strata-cache-root'] = 'strata-cache'
    node['gpu_devices'] = provider['resources']['gpu_devices'] = ['0'] if gpu else []
    native = parser.load_deployment(write_config(root, config))
    cluster = importlib.import_module('_spec217_ops.cluster')
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64}
    argv, _ = cluster._native_launch(native, native['actors'][-1], root, state)
    assert argv[argv.index('--offer-backend') + 1] == backend
    assert argv[argv.index('--compute-benchmark') + 1] == str(root / 'suite')
    node['gpu_devices'] = provider['resources']['gpu_devices'] = [] if gpu else ['0']
    with pytest.raises(parser.DeploymentConfigError, match='compute-benchmark'):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize('debug', (False, True))
@pytest.mark.parametrize('timing', (False, True))
def test_diagnostic_log_filter_requires_explicit_diagnostic_mode(
        ops, tmp_path, monkeypatch, debug, timing):
    cluster = importlib.import_module('_spec217_ops.cluster')
    mask = '*=NONE:ndn_svs.SVSPubSub=TRACE:ndn_service_framework.TimelineTrace=WARN'
    monkeypatch.setenv('NDNSF_DI_DIAGNOSTIC_LOG_FILTER', mask)
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64,
             'diagnostic_logging': debug, 'runtime_timing': timing}
    env = cluster._environment(tmp_path, tmp_path/'nfd.sock', 'repo', state)
    if debug:
        assert env['NDN_LOG'] == mask
    else:
        assert 'TRACE' not in env['NDN_LOG']
    assert 'NDNSF_DI_DIAGNOSTIC_LOG_FILTER' not in env


@pytest.mark.parametrize('mask', ('', 'a b', 'a\nb', 'x' * 4097))
def test_diagnostic_log_filter_rejects_invalid_values(ops, tmp_path, monkeypatch, mask):
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setenv('NDNSF_DI_DIAGNOSTIC_LOG_FILTER', mask)
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64,
             'diagnostic_logging': True}
    with pytest.raises(cluster.ClusterError, match='invalid NDNSF_DI_DIAGNOSTIC_LOG_FILTER'):
        cluster._environment(tmp_path, tmp_path/'nfd.sock', 'repo', state)


@pytest.mark.parametrize('debug', [False, True])
def test_slurm_binds_explicit_diagnostic_filter_to_submission(ops, tmp_path, monkeypatch, debug):
    import shlex

    slurm = importlib.import_module('_spec217_ops.slurm')
    variable = 'NDNSF_DI_DIAGNOSTIC_LOG_FILTER'
    mask = "*=NONE:ndnsf.di.RuntimeEvidence=WARN:literal='$(x)'"
    monkeypatch.setenv(variable, mask)
    release = tmp_path/'release.json'
    release.write_text('{}')
    config = {'deployment_id': 'diag', 'storage': {'evidence_root': str(tmp_path/'evidence')},
              'release': {'manifest': str(release)}}

    def check_script(_, config, script, **binding):
        command = shlex.split(script.read_text().splitlines()[-1])
        assert command[0] == 'exec'
        if debug:
            assert command[1:3] == ['/usr/bin/env', f'{variable}={mask}']
        else:
            assert all(not part.startswith(variable) for part in command)
        assert ('--debug' in command) is debug
        raise ValueError('checked submission script')

    monkeypatch.setattr(slurm.SlurmApptainerAdapter, 'prepare_deployment', check_script)
    with pytest.raises(ValueError, match='checked submission script'):
        slurm.up(config, tmp_path/'source.json', tmp_path/'state', 1, debug=debug)


@pytest.mark.parametrize('runner_entries', [0, 1])
def test_provider_native_launch_passes_cache_and_exact_transport_parameters(
        ops, deployment, runner_entries):
    parser, _ = ops
    base, config = deployment
    (base / 'trust-root-registry-v1.json').write_text('{}')
    (base / 'recipients.json').write_text(json.dumps({
        '/test/p0': 'key.pem', '/test/p1': 'key.pem'}))
    provider = config['actors'][-1]
    node = next(node for node in config['nodes'] if node['id'] == provider['node'])
    node['cpus'] += 4 - provider['resources']['cpus']
    provider['resources']['cpus'] = 4
    limits = {
        'onnx-cpu-threads': 4,
        'limit-cpu-millicores': 4000,
        'limit-memory-mib': 512,
        'limit-disk-mib': 1024,
        'limit-nic-mbps': 250,
        'nic-interface': 'p1-eth0',
        'disk-media': 'nvme',
    }
    config['actors'][-2]['parameters'] = {
        'limit-cpu-millicores': 500,
        'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'}
    config['actors'][-1]['parameters'] = {
        'ack-threads': 0,
        'artifact-cache-entries': 2,
        'tensor-on-demand': True,
        'tensor-auth': 'ecdsa-manifest',
        'selection-provisioned': True,
        'selection-offer-key-file': 'key.pem',
        'runner-cache-entries': runner_entries,
        'exact-packet-disk-mib': 1024,
        'tensor-segment-bytes': 7600,
        **limits,
        'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'}
    static = copy.deepcopy(config)
    static['actors'][-1]['parameters'].update(
        {'selection-provisioned': False, 'require-execution-lease': True})
    with pytest.raises(parser.DeploymentConfigError, match='selection-provisioned execution'):
        parser.load_deployment(write_config(base, static))
    (base / 'suite').mkdir()
    (base / 'suite' / 'suite.json').write_bytes(b'{}')
    (base / 'measurements').mkdir(mode=0o700)
    params = provider['parameters']
    params['compute-benchmark'] = 'suite'
    with pytest.raises(parser.DeploymentConfigError, match='requires a suite'):
        parser.load_deployment(write_config(base, config))
    params['compute-benchmark-store'] = 'measurements'
    params['compute-benchmark-digest'] = 'sha256:' + '0' * 64
    with pytest.raises(parser.DeploymentConfigError, match='suite digest mismatch'):
        parser.load_deployment(write_config(base, config))
    params['compute-benchmark-digest'] = 'sha256:' + hashlib.sha256(b'{}').hexdigest()
    (base / 'suite' / 'store').mkdir(mode=0o700)
    params['compute-benchmark-store'] = 'suite/store'
    with pytest.raises(parser.DeploymentConfigError, match='separate from the suite'):
        parser.load_deployment(write_config(base, config))
    params['compute-benchmark-store'] = 'measurements'
    native = parser.load_deployment(write_config(base, config))
    cluster = importlib.import_module('_spec217_ops.cluster')
    directory = base / 'native-inputs'
    directory.mkdir()
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64}
    argv, _ = cluster._native_launch(native, native['actors'][-1], directory, state)
    assert argv[argv.index('--ack-threads') + 1] == '0'
    assert argv[argv.index('--compute-benchmark') + 1] == str(base / 'suite')
    assert argv[argv.index('--compute-benchmark-store') + 1] == str(base / 'measurements')
    assert argv[argv.index('--compute-benchmark-digest') + 1] == params['compute-benchmark-digest']
    assert argv[argv.index('--artifact-cache-entries') + 1] == '2'
    assert '--tensor-on-demand' in argv
    assert argv[argv.index('--tensor-auth') + 1] == 'ecdsa-manifest'
    assert '--selection-provisioned' in argv
    assert '--require-execution-lease' not in argv
    assert argv[argv.index('--runner-cache-entries') + 1] == str(runner_entries)
    assert argv[argv.index('--exact-packet-disk-mib') + 1] == '1024'
    assert argv[argv.index('--tensor-segment-bytes') + 1] == '7600'
    for key, value in limits.items():
        assert argv[argv.index('--' + key) + 1] == str(value)
    assert '--enable-segment-manifest' not in argv
    assert '--disable-segment-manifest' not in argv
    other_argv, _ = cluster._native_launch(native, native['actors'][-2], directory, state)
    assert other_argv[other_argv.index('--limit-cpu-millicores') + 1] == '500'
    assert '--limit-nic-mbps' not in other_argv
    assert '--nic-interface' not in other_argv


@pytest.mark.parametrize(('parameters', 'message'), [
    ({'tensor-auth': 'bogus'}, 'unknown tensor authentication mode'),
    ({'tensor-auth': 'rsa', 'enable-segment-manifest': True}, 'conflicts with enable'),
    ({'tensor-auth': 'ecdsa-manifest', 'enable-segment-manifest': False}, 'conflicts with enable'),
    ({'onnx-cpu-threads': 0}, 'onnx-cpu-threads.*expected integer'),
    ({'onnx-cpu-threads': 2}, 'onnx-cpu-threads.*exceeds Provider'),
    ({'onnx-cpu-threads': 1, 'limit-cpu-millicores': 999}, 'onnx-cpu-threads.*exceeds Provider'),
    ({'onnx-cpu-threads': 4, 'offer-backend': 'onnxruntime-cuda'}, 'requires an ONNX CPU'),
    ({'limit-cpu-millicores': 1001}, r'limit-cpu-millicores.*exceeds limit 1000'),
    ({'limit-memory-mib': True}, r'limit-memory-mib.*expected integer'),
    ({'limit-disk-mib': 0}, r'limit-disk-mib.*expected integer'),
    ({'limit-nic-mbps': 2_147_483_648}, r'limit-nic-mbps.*exceeds limit'),
    ({'nic-interface': 'p0-eth0'}, r'nic-interface.*requires limit-nic-mbps'),
    ({'nic-interface': '../eth0', 'limit-nic-mbps': 250}, r'nic-interface.*invalid interface'),
    ({'disk-media': 'nvme'}, r'disk-media.*requires limit-disk-mib'),
    ({'limit-disk-mib': 64, 'disk-media': 'unknown'}, r'disk-media.*unsupported'),
])
def test_provider_native_launch_rejects_invalid_resource_limits(ops, deployment, parameters, message):
    parser, _ = ops
    root, config = deployment
    config['actors'][-1]['parameters'] = parameters
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize('selection_provisioned', [False, True])
def test_provider_native_launch_uses_model_files_only_for_fixed_startup(
        ops, deployment, selection_provisioned):
    parser, _ = ops
    root, config = deployment
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({'/test/p1': 'key.pem'}))
    config['actors'][-1]['parameters'] = {
        'selection-provisioned': selection_provisioned,
        'selection-offer-key-file': 'key.pem',
        'grant-authority-public-key': 'key.pem',
        'recipient-key-map': 'recipients.json',
    }
    native = parser.load_deployment(write_config(root, config))
    cluster = importlib.import_module('_spec217_ops.cluster')
    directory = root / 'native-inputs'
    directory.mkdir()
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64}
    if selection_provisioned:
        del native['model']
    argv, _ = cluster._native_launch(native, native['actors'][-1], directory, state)
    assert ('--selection-provisioned' in argv) is selection_provisioned
    for option in ('--plan', '--manifest', '--tokenizer-json'):
        assert (option in argv) is not selection_provisioned


def test_gguf_chat_uses_role_free_native_launch_and_local_source(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config['actors'] = [actor for actor in config['actors'] if actor['kind'] != 'repo']
    config['network'].pop('repo_service')
    config['requester'].pop('model_input')
    cache = root / 'gguf-cache'
    cache.mkdir()
    config['requester']['catalog'] = {
        'splitter': {'kind': 'GGUF_FOLDER'}, 'source': {'gguf_folder': cache.name}}
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({'/test/p1': 'key.pem'}))
    runtime = root / 'chat-runtime.json'
    runtime.write_text('{}')
    parameters = config['actors'][-1]['parameters'] = {
        'selection-provisioned': True, 'selection-offer-key-file': 'key.pem',
        'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json',
        'offer-backend': 'llama-server-cpu', 'gguf-chat-runtime-config': runtime.name,
    }
    frozen = parser.load_deployment(write_config(root, config))
    cluster = importlib.import_module('_spec217_ops.cluster')
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64}
    argv, _ = cluster._native_launch(frozen, frozen['actors'][-1], root, state)
    assert argv[argv.index('--gguf-chat-runtime-config') + 1] == str(runtime)
    assert {'--plan', '--manifest', '--tokenizer-json'}.isdisjoint(argv)
    requester = next(actor for actor in frozen['actors'] if actor['kind'] == 'requester')
    cluster._native_launch(frozen, requester, root, state)
    native = json.loads((root / 'requester.json').read_text())
    assert native['catalog']['source']['gguf_folder'] == str(cache)
    assert {'model_input', 'model_repository'}.isdisjoint(native)

    parameters['offer-backend'] = 'onnxruntime-cpu'
    with pytest.raises(parser.DeploymentConfigError, match='requires selection-provisioned'):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize('field, value', [
    ('placement_score_mode', 'untrusted'),
    ('placement_score_mode', 'request-cost'),
    ('placement_calibration', {}),
    ('require_resource_evidence', 'false'),
    ('probe_refresh', 'always'),
    ('probe_refresh', 'paired-short'),
    ('probe_refresh', 'short-period'),  # The default fixture is a host deployment.
])
def test_reject_invalid_resource_or_refresh_policy(ops, deployment, field, value):
    parser, _ = ops
    root, config = deployment
    config['requester'].setdefault('request', {})[field] = value
    with pytest.raises(parser.DeploymentConfigError, match=field):
        parser.load_deployment(write_config(root, config))


def test_paired_refresh_on_minindn(ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    config['requester'].setdefault('request', {})['probe_refresh'] = 'paired-short'
    parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize('constraint', [None, 'fixed_placement', 'roles'])
def test_dynamic_placement_config_requires_a_role_free_provider_pool(ops, deployment, constraint):
    parser, _ = ops
    root, config = deployment
    requester = config['requester']
    requester.setdefault('request', {})['placement_strategy'] = 'native-observation-aware-v4'
    if constraint == 'fixed_placement':
        requester['fixed_placement'] = {'role_providers': {'stage': '/test/p1'}}
    elif constraint == 'roles':
        config['actors'][-1]['parameters'] = {'roles': 'stage'}
    path = write_config(root, config)
    if constraint is None:
        loaded = parser.load_deployment(path)
        assert loaded['requester']['request']['placement_strategy'] == 'native-observation-aware-v4'
        assert 'fixed_placement' not in loaded['requester']
    else:
        with pytest.raises(parser.DeploymentConfigError, match=constraint):
            parser.load_deployment(path)
    assert not (root / 'state_root').exists()


def test_requester_provider_preferences_render_only_with_dynamic_placement(ops, deployment):
    parser, _ = ops
    root, config = deployment
    requester = config['requester']
    request = requester.setdefault('request', {})
    request['preferred_providers_by_role'] = {'Whole': '/test/p1'}
    path = write_config(root, config)
    loaded = parser.load_deployment(path)
    assert loaded['requester']['request']['preferred_providers_by_role'] == {'Whole': '/test/p1'}
    request['preferred_providers_by_role']['Whole'] = '/unknown/provider'
    with pytest.raises(parser.DeploymentConfigError, match='requires dynamic placement with declared Providers'):
        parser.load_deployment(write_config(root, config))
    request['preferred_providers_by_role']['Whole'] = '/test/p1'
    requester['fixed_placement'] = {'role_providers': {'Whole': '/test/p1'}}
    with pytest.raises(parser.DeploymentConfigError, match='requires dynamic placement with declared Providers'):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize(('enabled', 'gpu', 'valid'), [
    (None, True, True), (False, False, True), (True, True, True),
    (True, False, False), ('true', True, False),
])
def test_provider_compact_cublas_workspace(ops, deployment, monkeypatch, enabled, gpu, valid):
    parser, _ = ops
    root, config = deployment
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({'/test/p1': 'key.pem'}))
    provider = config['actors'][-1]
    provider['parameters'] = {
        'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'}
    if gpu:
        node = next(node for node in config['nodes'] if node['id'] == provider['node'])
        node['gpu_devices'] = ['0']
        provider['resources']['gpu_devices'] = ['0']
    if enabled is not None:
        provider['parameters']['cuda-compact-cublas-workspace'] = enabled
    path = write_config(root, config)
    if not valid:
        with pytest.raises(ValueError, match='provider.parameters.cuda-compact-cublas-workspace'):
            parser.load_deployment(path)
        return
    native = parser.load_deployment(path)
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setenv('CUBLAS_WORKSPACE_CONFIG', ':0:0')
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64}
    argv, env = cluster._native_launch(native, native['actors'][-1], root, state)
    assert '--cuda-compact-cublas-workspace' not in argv
    assert env.get('CUBLAS_WORKSPACE_CONFIG') == (':16:8' if enabled else None)


@pytest.mark.parametrize('debug', (False, True))
@pytest.mark.parametrize('timing', (False, True))
@pytest.mark.parametrize('core_budget', (None, 100, 600000))
@pytest.mark.parametrize('kv_option', ('sample-kv-state-values', 'capture-complete-kv-state'))
def test_cluster_native_launch_uses_isolated_env_and_only_this_providers_key(
        ops, deployment, monkeypatch, debug, timing, core_budget, kv_option):
    parser, _ = ops
    base, config = deployment
    (base / 'trust-root-registry-v1.json').write_text('{}')
    (base / 'other-provider-key.pem').write_bytes(b'other Provider configuration fixture\n')
    (base / 'recipients.json').write_text(json.dumps({
        '/8=test/8=p1': 'key.pem', '/test/p0': 'other-provider-key.pem'}))
    config['requester']['request'] = {'timeout_ms': 600000}
    config['actors'][-2]['parameters'] = {'grant-authority-public-key': 'key.pem',
        'recipient-key-map': 'recipients.json'}
    config['actors'][-1]['parameters'] = {'grant-authority-public-key': 'key.pem',
        'recipient-key-map': 'recipients.json', 'enable-admission-lease': False,
        'enable-segment-manifest': timing,
        'allow-selection-generation-options': True, 'repo-fetch-timeout-ms': 900000,
        kv_option: True,
        'conversation-retention-ms': 3600000, 'assembly-timeout-ms': 900000,
        'artifact-cache-max-mib': 131072}
    if core_budget is not None:
        config['actors'][-1]['parameters']['core-work-timeout-ms'] = core_budget
    if kv_option == 'capture-complete-kv-state':
        config['actors'][-1]['parameters']['capture-logits-output'] = 'model_logits'
    path = write_config(base, config)
    native = parser.load_deployment(path)
    cluster = importlib.import_module('_spec217_ops.cluster')
    directory = base / 'native-inputs'
    directory.mkdir()
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64,
             'diagnostic_logging': debug, 'runtime_timing': timing}
    monkeypatch.setenv('PYTHONPATH', '/development/only')
    monkeypatch.setenv('LD_LIBRARY_PATH', '/development/libs')
    monkeypatch.setenv('NDN_LOG', '*=TRACE')
    monkeypatch.setenv('NDNSF_DI_RUNTIME_TIMING', 'untrusted-shell-value')
    monkeypatch.setenv('NDNSF_PHASE_TIMING', 'untrusted-shell-value')
    monkeypatch.setenv('NDNSF_CONTROL_TIMING', 'untrusted-shell-value')
    monkeypatch.setenv('NDNSF_HYBRID_CRYPTO_TIMING', 'untrusted-shell-value')
    monkeypatch.setenv('NDNSF_TIMELINE_TRACE_SAMPLE_RATE', 'untrusted-shell-value')
    monkeypatch.setenv('NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS', 'untrusted-shell-value')
    argv, env = cluster._native_launch(native, native['actors'][-1], directory, state)
    assert argv[0] == str(base / 'release/bin/di-native-provider')
    assert '--allow-selection-generation-options' in argv
    assert f'--{kv_option}' in argv
    if kv_option == 'capture-complete-kv-state':
        assert argv[argv.index('--capture-logits-output') + 1] == 'model_logits'
    assert argv[argv.index('--repo-fetch-timeout-ms') + 1] == '900000'
    assert argv[argv.index('--conversation-retention-ms') + 1] == '3600000'
    assert argv[argv.index('--assembly-timeout-ms') + 1] == '900000'
    assert argv[argv.index('--artifact-cache-max-mib') + 1] == '131072'
    assert '--enable-admission-lease' not in argv
    assert ('--enable-segment-manifest' in argv) is timing
    assert ('--disable-segment-manifest' in argv) is (not timing)
    assert '--recipient-key-map' not in argv
    assert '--grant-authority-public-key' not in argv
    assert '--core-work-timeout-ms' not in argv
    assert env.get('NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS') == (
        str(core_budget) if core_budget is not None else None)
    assert native['actors'][-1]['parameters'].get('core-work-timeout-ms') == core_budget
    assert 'PYTHONPATH' not in env
    assert env['LD_LIBRARY_PATH'] == str(base / 'release/lib')
    assert env['NDN_LOG'] == ('*=DEBUG' if debug else (
        '*=NONE:ndnsf.di.RuntimeEvidence=WARN:ndn_service_framework.TimelineTrace=WARN:'
        'ndn_service_framework.ServiceProvider=WARN'
        if timing else '*=NONE'))
    for key in ('NDNSF_DI_RUNTIME_TIMING', 'NDNSF_PHASE_TIMING', 'NDNSF_CONTROL_TIMING',
                'NDNSF_HYBRID_CRYPTO_TIMING', 'NDNSF_TIMELINE_TRACE_SAMPLE_RATE'):
        assert env.get(key) == ('1' if timing else None)
    assert env['HOME'] == str(base / 'credentials/p1')
    assert env['NDN_CLIENT_TPM'] == 'tpm-file:'
    assert 'NDNSF_CONTROLLER_GENERATION_STATE' not in env
    mapping = Path(env['SPEC181_PROVIDER_RECIPIENT_KEY_MAP'])
    assert json.loads(mapping.read_text()) == {'/test/p1': str(base / 'key.pem')}
    assert mapping.stat().st_mode & 0o777 == 0o600
    for actor in native['actors'][:-1]:
        other_argv, other_env = cluster._native_launch(native, actor, directory, state)
        assert 'NDNSF_REQUEST_LARGE_FETCH_TIMEOUT_MS' not in other_env
        assert '--core-work-timeout-ms' not in other_argv


@pytest.mark.parametrize('limit', [None, 1, 141893, 1000000])
def test_requester_large_data_ims_limit_is_scoped(ops, deployment, monkeypatch, limit):
    parser, _ = ops
    root, config = deployment
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({'/test/p0': 'key.pem', '/test/p1': 'key.pem'}))
    for actor in config['actors']:
        if actor['kind'] == 'provider':
            actor['parameters'] = {
                'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'}
    if limit is not None:
        config['requester'].setdefault('limits', {})['large_data_ims_limit'] = limit
    native = parser.load_deployment(write_config(root, config))
    directory = root / 'native-inputs'
    directory.mkdir()
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64}
    key = 'NDNSF_REQUEST_LARGE_IMS_LIMIT'
    monkeypatch.setenv(key, '123')
    cluster = importlib.import_module('_spec217_ops.cluster')
    for actor in native['actors']:
        _, env = cluster._native_launch(native, actor, directory, state)
        if actor['kind'] == 'requester' and limit is not None:
            assert env[key] == str(limit)
        else:
            assert key not in env


@pytest.mark.parametrize('limit', [0, -1, True, 1.0, '141893', None, 1000001])
def test_requester_large_data_ims_limit_rejects_invalid_values(ops, deployment, limit):
    parser, _ = ops
    root, config = deployment
    config['requester'].setdefault('limits', {})['large_data_ims_limit'] = limit
    with pytest.raises(parser.DeploymentConfigError, match=r'requester\.limits\.large_data_ims_limit'):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize('budget', [100, 30000, 600000])
def test_provider_core_work_timeout_validation_is_read_only(ops, deployment, budget):
    parser, _ = ops
    root, config = deployment
    config['requester']['request'] = {'timeout_ms': 600000}
    config['actors'][-1]['parameters'] = {'core-work-timeout-ms': budget}
    path = write_config(root, config)
    before = sorted(str(item.relative_to(root)) for item in root.rglob('*'))
    translated = parser.load_deployment(path)
    assert translated['actors'][-1]['parameters'] == {'core-work-timeout-ms': budget}
    assert sorted(str(item.relative_to(root)) for item in root.rglob('*')) == before
    assert json.loads(path.read_text()) == config


@pytest.mark.parametrize('budget', [0, 99, -1, True, False, 100.0, 600000.0,
                                  '600000', None, [], {}])
def test_provider_core_work_timeout_rejects_invalid_types_and_minimum(ops, deployment, budget):
    parser, _ = ops
    root, config = deployment
    config['requester']['request'] = {'timeout_ms': 600000}
    config['actors'][-1]['parameters'] = {'core-work-timeout-ms': budget}
    with pytest.raises(parser.DeploymentConfigError, match='expected integer >= 100'):
        parser.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize('budget, request_timeout, message', [
    (600001, 700000, '600000'), (1000, 999, r'exceeds requester\.request\.timeout_ms')])
def test_provider_core_work_timeout_rejects_excess_budget(
        ops, deployment, budget, request_timeout, message):
    parser, _ = ops
    root, config = deployment
    config['requester']['request'] = {'timeout_ms': request_timeout}
    config['actors'][-1]['parameters'] = {'core-work-timeout-ms': budget}
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize('request_timeout', ['absent', None, True, False, 0, -1, 100.0, '600000'])
def test_provider_core_work_timeout_requires_explicit_integer_request_budget(
        ops, deployment, request_timeout):
    parser, _ = ops
    root, config = deployment
    config['requester']['request'] = (
        {} if request_timeout == 'absent' else {'timeout_ms': request_timeout})
    config['actors'][-1]['parameters'] = {'core-work-timeout-ms': 100}
    with pytest.raises(parser.DeploymentConfigError, match=r'requester\.request\.timeout_ms'):
        parser.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize('kind', ['controller', 'artifact-authority', 'requester', 'repo'])
def test_provider_core_work_timeout_rejects_other_actor_kinds(ops, deployment, kind):
    parser, _ = ops
    root, config = deployment
    actor = next(row for row in config['actors'] if row['kind'] == kind)
    actor['parameters'] = {'core-work-timeout-ms': 100}
    expected = 'repo.parameters:unknown fields' if kind == 'repo' else 'role parameters belong'
    with pytest.raises(parser.DeploymentConfigError, match=expected):
        parser.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


@pytest.mark.parametrize('kind', ['provider', 'requester'])
def test_provider_core_work_timeout_rejects_external_process_ownership(ops, deployment, kind):
    parser, _ = ops
    root, config = deployment
    config['requester']['request'] = {'timeout_ms': 600000}
    config['actors'][-1]['parameters'] = {'core-work-timeout-ms': 100}
    actor = next(row for row in config['actors'] if row['kind'] == kind)
    for key in ('node', 'credential_home', 'resources'):
        actor.pop(key)
    actor['external'] = True
    if kind == 'requester':
        config['requester'] = {}
        message = 'managed Requester'
    else:
        actor['parameters'] = {'core-work-timeout-ms': 100}
        message = 'external references cannot own process inputs'
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


def test_controller_generation_path_is_stable_private_and_native_owned(
        ops, deployment, monkeypatch):
    parser, _ = ops
    base, config = deployment
    path = write_config(base, config)
    native = parser.load_deployment(path)
    actor = next(a for a in native['actors'] if a['kind'] == 'controller')
    cluster = importlib.import_module('_spec217_ops.cluster')
    monkeypatch.setenv('NDNSF_CONTROLLER_GENERATION_STATE', '/tmp/unrelated-generation')
    monkeypatch.setenv('NDNSF_CONTROLLER_HANDOFF', '/tmp/unrelated-handoff')
    monkeypatch.setenv('NDNSF_CONTROLLER_MIN_VERSION', '999:1')
    expected = str(Path(actor['credential_home']) / '.ndn/controller-generation.state')
    for boot in ('a' * 32, 'b' * 32):
        state = {'boot_id': boot, 'configuration_sha256': 'c' * 64}
        _, env = cluster._native_launch(native, actor, base, state)
        assert env['NDNSF_CONTROLLER_GENERATION_STATE'] == expected
        assert 'NDNSF_CONTROLLER_HANDOFF' not in env
        assert 'NDNSF_CONTROLLER_MIN_VERSION' not in env
    assert not Path(expected).exists()  # The native Controller owns its state writes.
    handoff = base / 'controller-signer-handoff.ndn'
    handoff.write_bytes(b'opaque-native-handoff')
    controller = next(a for a in config['actors'] if a['kind'] == 'controller')
    controller.setdefault('parameters', {})['signer-handoff-file'] = str(handoff)
    providers = [a for a in config['actors'] if a['kind'] == 'provider']
    (base / 'trust-root-registry-v1.json').write_text('{}')
    (base / 'recipients.json').write_text(json.dumps({a['identity']: 'key.pem' for a in providers}))
    for provider in providers:
        provider.setdefault('parameters', {}).update({
            'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'})
    config['security']['controller_min_version'] = '18446744073709551615:1'
    native = parser.load_deployment(write_config(base, config))
    for actor in native['actors']:
        _, env = cluster._native_launch(native, actor, base, state)
        assert env.get('NDNSF_CONTROLLER_HANDOFF') == (
            str(handoff) if actor['kind'] == 'controller' else None)
        assert env['NDNSF_CONTROLLER_MIN_VERSION'] == '18446744073709551615:1'


@pytest.mark.parametrize('value', ['0:1', '1:0', '01:1', '1:1:1', '18446744073709551616:1', 1])
def test_controller_minimum_version_must_have_two_nonzero_uint64_fields(ops, deployment, value):
    parser, _ = ops
    base, config = deployment
    config['security']['controller_min_version'] = value
    with pytest.raises(parser.DeploymentConfigError, match='security.controller_min_version'):
        parser.load_deployment(write_config(base, config))


def test_controller_checkpoint_is_private_native_runtime_state(ops, deployment, monkeypatch):
    parser, _ = ops
    base, config = deployment
    cluster = importlib.import_module('_spec217_ops.cluster')
    controller = next(a for a in config['actors'] if a['kind'] == 'controller')
    ring = base / 'controller.ring'
    ring.write_text('controller-abe ' + 'a' * 64 + '\n')
    ring.chmod(0o600)
    controller['file_keyring'] = str(ring)
    directory = base / 'independent-recovery'
    directory.mkdir(mode=0o700)
    checkpoint = directory / 'controller.checkpoint'
    security = config['security']
    security['controller_recovery_checkpoint'] = str(checkpoint)
    security['controller_recovery_import_sha256'] = 'sha256:' + 'b' * 64
    security['controller_recovery_import_witness_sha256'] = 'sha256:' + 'c' * 64
    security['controller_policy_lease_ms'] = 12000
    security['controller_policy_max_lease_ms'] = 15000
    security['controller_policy_clock_skew_ms'] = 125
    providers = [a for a in config['actors'] if a['kind'] == 'provider']
    (base / 'trust-root-registry-v1.json').write_text('{}')
    (base / 'recipients.json').write_text(json.dumps({a['identity']: 'key.pem' for a in providers}))
    for provider in providers:
        provider.setdefault('parameters', {}).update({
            'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'})
    monkeypatch.setenv('NDNSF_CONTROLLER_RECOVERY_CHECKPOINT', '/tmp/unrelated-checkpoint')
    native = parser.load_deployment(write_config(base, config))
    state = {'boot_id': 'a' * 32, 'configuration_sha256': 'c' * 64}
    for actor in native['actors']:
        _, env = cluster._native_launch(native, actor, base, state)
        owns_checkpoint = actor['kind'] == 'controller'
        assert env.get('NDNSF_CONTROLLER_RECOVERY_CHECKPOINT') == (
            str(checkpoint) if owns_checkpoint else None)
        assert env.get('NDNSF_CONTROLLER_RECOVERY_IMPORT_SHA256') == (
            security['controller_recovery_import_sha256'] if owns_checkpoint else None)
        assert env.get('NDNSF_CONTROLLER_RECOVERY_IMPORT_WITNESS_SHA256') == (
            security['controller_recovery_import_witness_sha256'] if owns_checkpoint else None)
        assert env.get('NDNSF_CONTROLLER_POLICY_LEASE_MS') == (
            '12000' if owns_checkpoint else None)
        receives_leases = actor['kind'] in ('requester', 'provider')
        assert env.get('NDNSF_CONTROLLER_POLICY_MAX_LEASE_MS') == (
            '15000' if receives_leases else None)
        assert env.get('NDNSF_CONTROLLER_POLICY_CLOCK_SKEW_MS') == (
            '125' if receives_leases else None)
    assert not checkpoint.exists()

    for invalid_lease in (True, 4999, 300001):
        security['controller_policy_lease_ms'] = invalid_lease
        with pytest.raises(parser.DeploymentConfigError, match='security.controller_policy_lease_ms'):
            parser.load_deployment(write_config(base, config))
    security['controller_policy_lease_ms'] = 12000
    for key, value in (('controller_policy_max_lease_ms', 11999),
                       ('controller_policy_max_lease_ms', 300001),
                       ('controller_policy_clock_skew_ms', -1),
                       ('controller_policy_clock_skew_ms', 1001)):
        restore = security[key]
        security[key] = value
        with pytest.raises(parser.DeploymentConfigError, match='security.' + key):
            parser.load_deployment(write_config(base, config))
        security[key] = restore

    security['controller_recovery_bootstrap'] = True
    with pytest.raises(parser.DeploymentConfigError, match='security.controller_recovery_bootstrap'):
        parser.load_deployment(write_config(base, config))
    digest = security.pop('controller_recovery_import_sha256')
    with pytest.raises(parser.DeploymentConfigError, match='security.controller_recovery_bootstrap'):
        parser.load_deployment(write_config(base, config))
    witness_digest = security.pop('controller_recovery_import_witness_sha256')
    native = parser.load_deployment(write_config(base, config))
    for actor in native['actors']:
        _, env = cluster._native_launch(native, actor, base, state)
        assert env.get('NDNSF_CONTROLLER_RECOVERY_BOOTSTRAP') == (
            '1' if actor['kind'] == 'controller' else None)
    security.pop('controller_recovery_bootstrap')
    security['controller_recovery_import_sha256'] = digest
    security['controller_recovery_import_witness_sha256'] = witness_digest

    security['controller_recovery_checkpoint'] = str(Path(controller['credential_home']) /
                                                     'copied-with-state')
    with pytest.raises(parser.DeploymentConfigError, match='checkpoint directory overlaps'):
        parser.load_deployment(write_config(base, config))
    security.pop('controller_recovery_checkpoint')
    with pytest.raises(parser.DeploymentConfigError, match='security.controller_recovery_import'):
        parser.load_deployment(write_config(base, config))


def test_file_keyrings_are_bound_only_to_their_native_owners(ops, deployment, monkeypatch):
    parser, _ = ops
    base, config = deployment
    cluster = importlib.import_module('_spec217_ops.cluster')
    rings = {}
    for kind in ('controller', 'requester'):
        ring = base / (kind + '.ring')
        ring.write_text('test path fixture')
        ring.chmod(0o600)
        rings[kind] = str(ring)
        next(a for a in config['actors'] if a['kind'] == kind)['file_keyring'] = str(ring)
    providers = [a for a in config['actors'] if a['kind'] == 'provider']
    (base / 'trust-root-registry-v1.json').write_text('{}')
    (base / 'recipients.json').write_text(json.dumps({a['identity']: 'key.pem' for a in providers}))
    for provider in providers:
        provider.setdefault('parameters', {}).update({
            'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'})
    monkeypatch.setenv('NDNSF_FILE_KEYRING', '/unrelated-ring')
    normalized = parser.load_deployment(write_config(base, config))
    state = {'boot_id': 'a' * 32, 'configuration_sha256': 'b' * 64}
    for actor in normalized['actors']:
        _, env = cluster._native_launch(normalized, actor, base, state)
        assert env.get('NDNSF_FILE_KEYRING') == rings.get(actor['kind'])
    assert 'NDNSF_FILE_KEYRING' not in cluster._environment(base, '/unused.sock', 'nfd', state)

    requester = next(a for a in config['actors'] if a['kind'] == 'requester')
    requester['file_keyring'] = rings['controller']
    with pytest.raises(parser.DeploymentConfigError, match='require distinct files'):
        parser.load_deployment(write_config(base, config))

    for actor in config['actors']:
        actor.pop('file_keyring', None)
    config['security']['file_keyring'] = rings['controller']
    normalized = parser.load_deployment(write_config(base, config))
    for actor in normalized['actors']:
        _, env = cluster._native_launch(normalized, actor, base, state)
        expected = rings['controller'] if actor['kind'] in rings else None
        assert env.get('NDNSF_FILE_KEYRING') == expected


def test_cluster_cancellation_after_intent_does_not_spawn_requester(ops, deployment, monkeypatch):
    with management_operation(ops, deployment) as (cluster, _, root, state, _):
        env = cluster._environment(deployment[0], deployment[0] / 'nfd.sock', 'requester', state)

        def cancelled():
            raise cluster.ClusterError('DEPLOYMENT_CANCELLED')

        def forbidden(*args, **kwargs):
            raise AssertionError('Popen called after cancellation')

        with monkeypatch.context() as patch:
            patch.setattr(cluster.subprocess, 'Popen', forbidden)
            with pytest.raises(cluster.ClusterError, match='DEPLOYMENT_CANCELLED'):
                cluster._spawn(state, root, 'requester', 'requester', [sys.executable], env, cancelled)
        persisted = cluster._read_state(root)
        assert persisted['launches'][-1]['spawn_failed'] is True
        assert not persisted['launches'][-1].get('proof')


@pytest.mark.parametrize('observation', ('initial-empty', 'always-empty', 'cancel', 'early-exit',
                                       'early-exit-namespace'))
def test_cluster_spawn_requires_complete_real_child_identity(
        ops, deployment, monkeypatch, observation):
    with management_operation(ops, deployment) as (cluster, _, root, state, _):
        env = cluster._environment(deployment[0], deployment[0] / 'nfd.sock', 'p2', state)
        identity = cluster.process_identity
        popen = subprocess.Popen
        children = []
        observations = []

        def start(*args, **kwargs):
            child = popen(*args, **kwargs)
            children.append(child)
            if observation.startswith('early-exit'):
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    try:
                        current = identity(child.pid)
                    except OSError:
                        # Exiting between stat and environ is still unobserved;
                        # wait for actual Z without reaping or weakening proof.
                        current = None
                    if current and current['state'] == 'Z':
                        break
                    time.sleep(0.01)
                else:
                    raise AssertionError('test child did not become an unreaped zombie')
            return child

        def observe(pid):
            current = identity(pid)
            if current and not observation.startswith('early-exit') and (
                    not observations or observation in ('always-empty', 'cancel')):
                current = dict(current, bindings={key: '' for key in env
                    if key.startswith('NDNSF_DEPLOYMENT_')})
            observations.append(current)
            return current

        def guard():
            if observation == 'cancel' and observations:
                raise cluster.ClusterError('DEPLOYMENT_CANCELLED')

        def forbidden_signal(*args, **kwargs):
            raise AssertionError('capture attempted cleanup without confirmed ownership')

        monkeypatch.setattr(cluster.subprocess, 'Popen', start)
        monkeypatch.setattr(cluster, 'process_identity', observe)
        monkeypatch.setattr(cluster, 'stop_owned', forbidden_signal)
        code = 'raise SystemExit(7)' if observation.startswith('early-exit') else 'import time; time.sleep(60)'
        try:
            if observation == 'early-exit-namespace':
                with pytest.raises(cluster.ClusterError, match='exited before network namespace admission: p2:7'):
                    cluster._spawn(state, root, 'p2', 'provider',
                                   [sys.executable, '-c', code], env, guard,
                                   network_namespace=os.readlink('/proc/self/ns/net'))
                row = state['launches'][-1]
                assert cluster._valid_intent(row, state)
                assert cluster.owned_state(row['proof']) == 'EXITED'
                assert 'network_namespace' not in row
            elif observation in ('always-empty', 'cancel'):
                message = ('DEPLOYMENT_CANCELLED' if observation == 'cancel'
                           else 'cannot capture native process identity')
                with pytest.raises(cluster.ClusterError, match=message):
                    cluster._spawn(state, root, 'p2', 'provider',
                                   [sys.executable, '-c', code], env, guard)
                row = cluster._read_state(root)['launches'][-1]
                assert not row.get('proof') and not row.get('spawn_failed')
            else:
                _, row = cluster._spawn(state, root, 'p2', 'provider',
                                        [sys.executable, '-c', code], env, guard)
                assert row['proof']['bindings'] == row['bindings']
                assert cluster._valid_intent(row, state)
                assert cluster.owned_state(row['proof']) == (
                    'EXITED' if observation == 'early-exit' else 'RUNNING')
                assert cluster._read_state(root)['launches'][-1]['proof'] == row['proof']
                if observation == 'initial-empty':
                    assert len(observations) >= 2
            assert len(children) == 1
        finally:
            # Fixture owns these exact real children; no production cleanup is bypassed.
            for child in children:
                try:
                    os.killpg(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                child.wait(timeout=5)


def test_cpu_translation_is_cwd_independent_and_does_not_create_state(ops, deployment, monkeypatch):
    parser, _ = ops
    root, config = deployment
    path = write_config(root, config)
    before = sorted(str(item.relative_to(root)) for item in root.rglob("*"))
    monkeypatch.chdir(root.parent)
    translated = parser.load_deployment(path)
    assert translated["requester"]["core"] == {
        "requester_identity": "/test/requester", "authority_identity": "/test/controller",
        "group": "/test/group", "trust_schema_file": str(root / "trust.conf")}
    assert translated["requester"]["grant"]["authority_identity"] == "/test/authority"
    assert translated["requester"]["turns"][0]["output_file"] == str(root / "evidence_root/output.json")
    assert sorted(str(item.relative_to(root)) for item in root.rglob("*")) == before
    assert parser.check_deployment(path)["native_admission"] == "NOT_RUN"


@pytest.fixture
def conversation_deployment(deployment):
    root, config = deployment
    (root / "conversation.key").write_bytes(b"k" * 32)
    (root / "conversation.key").chmod(0o600)
    config["requester"]["request"] = {"security_policy_digest": "sha256:" + "a" * 64}
    config["requester"]["conversation"] = {
        "schema": "ndnsf-di-native-conversation-v1",
        "journal": {"identity": "requester", "state_root": "state_root/conversation",
                    "keys": [{"id": "active", "file": "conversation.key"}]},
        "owner": {"requester_identity": "/test/requester", "service_name": "/test/inference",
                  "security_domain_digest": "sha256:" + "a" * 64}}
    return root, config


@pytest.mark.parametrize("turn", [{"retention_duration_ms": 3600000},
                                 {"retention_deadline_ms": 2000000000000}])
def test_conversation_retention_configuration_is_preserved(ops, conversation_deployment, turn):
    parser, _ = ops
    root, config = conversation_deployment
    config["requester"]["conversation"]["turn"] = turn
    path = write_config(root, config)
    before = sorted(str(p.relative_to(root)) for p in root.rglob("*"))
    assert parser.load_deployment(path)["requester"]["conversation"]["turn"] == turn
    assert sorted(str(p.relative_to(root)) for p in root.rglob("*")) == before


@pytest.mark.parametrize("turn", [
    {"retention_duration_ms": value} for value in (None, True, False, 0, -1, 1.5, "600000", 3600001)
] + [{"retention_deadline_ms": value} for value in (None, True, 0, -1, 2**64)] + [
    {"retention_duration_ms": 600000, "retention_deadline_ms": 2000000000000}])
def test_conversation_invalid_retention_rejects_before_side_effects(ops, conversation_deployment, turn):
    parser, _ = ops
    root, config = conversation_deployment
    config["requester"]["conversation"]["turn"] = turn
    path = write_config(root, config)
    before = sorted(str(p.relative_to(root)) for p in root.rglob("*"))
    with pytest.raises(parser.DeploymentConfigError):
        parser.load_deployment(path)
    assert sorted(str(p.relative_to(root)) for p in root.rglob("*")) == before


def test_conversation_paths_are_relocated_without_creating_journal(ops, conversation_deployment, monkeypatch):
    parser, _ = ops
    root, config = conversation_deployment
    path = write_config(root, config)
    before = sorted(str(p.relative_to(root)) for p in root.rglob("*"))
    monkeypatch.chdir(root.parent)
    translated = parser.load_deployment(path)["requester"]["conversation"]
    assert translated["journal"]["state_root"] == str(root / "state_root/conversation")
    assert translated["journal"]["keys"][0]["file"] == str(root / "conversation.key")
    assert translated["owner"] == config["requester"]["conversation"]["owner"]
    assert sorted(str(p.relative_to(root)) for p in root.rglob("*")) == before


@pytest.mark.parametrize("case", ["journal", "owner", "keys", "key_file", "requester",
                                  "service", "security", "overlap", "identity_parent",
                                  "identity_separator"])
def test_conversation_missing_conflicting_and_overlapping_inputs_reject(
        ops, conversation_deployment, case):
    parser, _ = ops
    root, config = conversation_deployment
    conversation = config["requester"]["conversation"]
    if case in ("journal", "owner"):
        del conversation[case]
    elif case == "keys":
        conversation["journal"]["keys"] = []
    elif case == "key_file":
        conversation["journal"]["keys"][0]["file"] = "absent.key"
    elif case == "requester":
        conversation["owner"]["requester_identity"] = "/test/other"
    elif case == "service":
        conversation["owner"]["service_name"] = "/test/other"
    elif case == "security":
        conversation["owner"]["security_domain_digest"] = "sha256:" + "b" * 64
    elif case == "identity_parent":
        conversation["journal"]["identity"] = ".."
    elif case == "identity_separator":
        conversation["journal"]["identity"] = "other/requester"
    else:
        conversation["journal"]["state_root"] = str(root)
    with pytest.raises(parser.DeploymentConfigError):
        parser.load_deployment(write_config(root, config))
    assert not (root / "state_root").exists()


@pytest.mark.parametrize("field", ["output_file", "checkpoint_output_file"])
@pytest.mark.parametrize("file", ["journal.jsonl", "journal.lock"])
def test_conversation_outputs_cannot_overwrite_native_journal(
        ops, conversation_deployment, field, file):
    parser, _ = ops
    root, config = conversation_deployment
    config["requester"]["turns"][0][field] = "state_root/conversation/requester/" + file
    with pytest.raises(parser.DeploymentConfigError, match="output overlaps native conversation journal"):
        parser.load_deployment(write_config(root, config))
    assert not (root / "state_root").exists()


@pytest.mark.parametrize('identity', ['/test/p1', '/8=test/8=p1'])
def test_provider_grant_references_select_only_own_key(ops, deployment, identity):
    parser, _ = ops
    root, config = deployment
    (root / "trust-root-registry-v1.json").write_text('{}')
    mapping = root / "recipients.json"
    # A different actor's node-local private key need not exist on this node.
    mapping.write_text(json.dumps({"/8=test/8=p1": "key.pem", "/test/p0": "/absent/key.pem"}))
    actor = config["actors"][-1]
    actor['identity'] = identity
    actor["parameters"] = {"grant-authority-public-key": "key.pem",
                           "recipient-key-map": "recipients.json"}
    parsed = parser.load_deployment(write_config(root, config))
    params = parsed["actors"][-1]["parameters"]
    assert params["recipient-key-map"] == str(mapping)
    assert parser.provider_recipient_map(mapping, actor["identity"]) == {
        identity: str(root / "key.pem")}
    assert not (root / "state_root").exists()


@pytest.mark.parametrize('case,expected', [
    ('partial', 'required together'), ('registry', 'required input is unavailable'),
    ('identity', 'no recipient key'), ('duplicate', 'duplicate canonical'),
    ('key', 'private key file is unavailable'), ('value', 'expected nonempty text'),
])
def test_provider_grant_reference_failures_precede_mutation(ops, deployment, case, expected):
    parser, _ = ops
    root, config = deployment
    registry = root / "trust-root-registry-v1.json"
    registry.write_text('{}')
    mapping = root / "recipients.json"
    entries = {"/test/p1": "key.pem"}
    params = {"grant-authority-public-key": "key.pem", "recipient-key-map": "recipients.json"}
    if case == 'partial':
        del params['recipient-key-map']
    elif case == 'registry':
        registry.unlink()
    elif case == 'identity':
        entries = {"/test/p0": "key.pem"}
    elif case == 'duplicate':
        entries['/8=test/8=p1'] = 'key.pem'
    elif case == 'key':
        entries['/test/p1'] = 'absent.pem'
    else:
        entries['/test/p1'] = 7
    mapping.write_text(json.dumps(entries))
    config['actors'][-1]['parameters'] = params
    with pytest.raises(parser.DeploymentConfigError, match=expected):
        parser.load_deployment(write_config(root, config))
    assert not (root / 'state_root').exists()


def test_three_gpu_providers_and_explicit_sharing(ops, deployment):
    parser, _ = ops
    root, config = deployment
    third = copy.deepcopy(config["actors"][-1])
    third.update(id="p2", identity="/test/p2", credential_home="credentials/p2")
    (root / third["credential_home"]).mkdir()
    config["actors"].append(third)
    config["nodes"][0]["gpu_devices"] = ["0", "1", "2"]
    for index, actor in enumerate(config["actors"][-3:]):
        actor["resources"]["gpu_devices"] = [str(index)]
        actor["parameters"] = {"offer-backend": "onnxruntime-cuda"}
    parser.load_deployment(write_config(root, config))
    config["actors"][-1]["resources"]["gpu_devices"] = ["0"]
    with pytest.raises(parser.DeploymentConfigError, match="shared device"):
        parser.load_deployment(write_config(root, config))
    for actor in (config["actors"][-3], config["actors"][-1]):
        actor["resources"]["allow_sharing"] = True
    parser.load_deployment(write_config(root, config))


def test_cpu_overcommit_requires_every_reservation_to_opt_in(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config["nodes"][0]["cpus"] = 1
    for actor in config["actors"]:
        actor["resources"]["allow_sharing"] = True
    parser.load_deployment(write_config(root, config))
    config["actors"][0]["resources"]["allow_sharing"] = False
    with pytest.raises(parser.DeploymentConfigError, match="CPU overcommit"):
        parser.load_deployment(write_config(root, config))


def test_library_link_identity_and_existing_native_provider_references(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config["requester"]["request"] = {"provider_names": ["/test/p0"]}
    config["requester"]["fixed_placement"] = {"role_providers": {"stage-0": "/test/p1"}}
    library = root / "release/lib/libndn-service-framework.so"
    target = library.with_suffix(".so.0.1.0")
    library.rename(target)
    library.symlink_to(target.name)
    ledger_path = root / "installed.json"
    ledger = json.loads(ledger_path.read_text())
    ledger["files"][str(target)] = ledger["files"][str(library)]
    ledger["files"][str(library)] = {"installed": {"kind": "symlink", "mode": 0o777, "target": target.name}}
    ledger_path.write_text(json.dumps(ledger))
    path = write_config(root, config)
    parser.load_deployment(path)
    library.unlink()
    library.symlink_to("different.so")
    with pytest.raises(parser.DeploymentConfigError, match="library link identity mismatch"):
        parser.load_deployment(path)


def test_optional_owned_and_external_repo(ops, deployment):
    parser, _ = ops
    root, config = deployment
    repo = {"id": "repo", "kind": "repo", "identity": "/test/repo", "external": True}
    config["actors"] = [actor for actor in config['actors'] if actor['kind'] != 'repo'] + [repo]
    config["network"]["repo_service"] = "/test/repo-service"
    parsed = parser.load_deployment(write_config(root, config))
    assert parsed["actors"][-1]["external"] is True
    (root / "credentials/repo").mkdir(exist_ok=True)
    repo.update(external=False, node="local", credential_home="credentials/repo", resources={"cpus": 1})
    parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize("kind, payload", [("artifact-authority", "artifact_authority"),
                                            ("requester", "requester"), ("controller", None)])
def test_external_roles_do_not_require_private_process_inputs(ops, deployment, kind, payload):
    parser, _ = ops
    root, config = deployment
    actor = next(row for row in config["actors"] if row["kind"] == kind)
    for key in ("node", "credential_home", "resources"):
        actor.pop(key)
    actor["external"] = True
    if payload:
        config[payload] = {}
    else:
        config["security"].pop("controller_policy")
        (root / "policy.json").unlink()
    parsed = parser.load_deployment(write_config(root, config))
    assert next(row for row in parsed["actors"] if row["kind"] == kind)["external"]


def test_provider_production_options_retain_native_contracts(ops, deployment):
    parser, _ = ops
    root, config = deployment
    parameters = {
        "allow-selection-generation-options": True, "enable-admission-lease": True,
        "require-execution-lease": True, "execution-policy": "LEGACY_READY_SET_V1",
        "admission-lease-ttl-ms": 1000,
    }
    config["actors"][-1]["parameters"] = parameters
    parsed = parser.load_deployment(write_config(root, config))
    assert parsed["actors"][-1]["parameters"] == parameters
    parameters["require-execution-lease"] = False
    with pytest.raises(parser.DeploymentConfigError, match="requires execution lease"):
        parser.load_deployment(write_config(root, config))


def _tiger_config(root, config):
    image = root / "candidate.sif"
    image.write_bytes(b"image digest fixture, not a runnable SIF")
    record = {
        'schemaVersion': 'ndnsf-local-sif-build-v3', 'status': 'BUILT_UNQUALIFIED',
        'buildInput': {'method': 'local-apptainer-definition'},
        'sourceValidation': {'status': 'PASS'}, 'hostRole': 'apptainer-driver-only',
        'containerNativeBuild': {
            'status': 'PASS', 'schemaVersion': 'spec170-sif-build-boundary-v2',
            'containerNativeBuild': True, 'runtimeLayout': 'installed-v1',
            'cleanDependencyBaseRequired': True, 'staleBaseArtifactsReplaced': False,
            'hostBinaryInputs': [],
        },
        'sif': {'path': str(image), 'bytes': image.stat().st_size,
                'sha256': 'sha256:' + hashlib.sha256(image.read_bytes()).hexdigest()},
    }
    _write_tiger_record(root, record)
    config["platform"] = {
        "kind": "slurm-apptainer", "sif": "candidate.sif",
        "build_record": "build-record.json",
        "sif_sha256": "sha256:" + hashlib.sha256(image.read_bytes()).hexdigest(),
        "apptainer": sys.executable,
        "slurm": {"partition": "fixture", "account": "fixture", "wallTime": "00:10:00",
                  "tasksPerNode": 1, "cpusPerTask": 8, "memory": "8G", "gpu": {"type": "fixture", "count": 1}},
    }
    config["release"]["prefix"] = "/opt/remote-image-runtime"
    for obj in (config["security"], config["model"]):
        for key in obj:
            obj[key] = "/remote/inputs/" + obj[key]
    for key in config["storage"].keys() - {"max_bytes"}:
        config["storage"][key] = "/remote/" + key
    config["nodes"][0]["host"] = "allocation-node-0"
    config["nodes"][0]["nfd"]["socket"] = "/remote/nfd.sock"
    for actor in config["actors"]:
        actor["credential_home"] = "/remote/credentials/" + actor["id"]
    config["requester"]["grant"]["requester_private_key_file"] = "/remote/requester-private.pem"
    config["requester"]["grant"]["authority_public_key_file"] = "/remote/authority-public.pem"
    config["requester"]["catalog"]["source"]["file"] = "/remote/model.onnx"
    for key in ('preparation_state_file', 'private_handle_file'):
        config['requester']['model_input'][key] = '/remote/private-model/' + Path(
            config['requester']['model_input'][key]).name
    for turn in config["requester"]["turns"]:
        for key in turn:
            turn[key] = "/remote/" + turn[key]
    authority = config["artifact_authority"]["authority"]
    for key in ("authority_private_key_file", "requester_public_key_file", "content_key_file"):
        authority[key] = "/remote/" + authority[key]
    authority["recipient_public_key_files"] = {"/test/p0": "/remote/provider-public.pem"}
    return config


def _write_tiger_record(root, record):
    record.pop('recordDigest', None)
    record['recordDigest'] = 'sha256:' + hashlib.sha256(
        json.dumps(record, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
    (root / 'build-record.json').write_text(json.dumps(record))


def test_slurm_gguf_requires_the_packaged_native_index(ops, deployment):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    index, inventory, metadata, _ = configure_gguf_paths(config, root)
    path = write_config(root, config)
    with pytest.raises(parser.DeploymentConfigError, match='requires the native index'):
        parser.load_deployment(path)
    record = json.loads((root / 'build-record.json').read_text())
    record['containerNativeBuild']['ggufMaterialIndex'] = True
    _write_tiger_record(root, record)
    checked = parser.load_deployment(path)
    assert checked['requester']['catalog']['source'] == {
        'gguf_material_index': str(index), 'gguf_role_index': str(inventory),
        'gguf_metadata_directory': str(metadata)}
    config['requester']['catalog']['splitter']['resources_by_role'] = {
        'Stage0': {'backends': ['deepseek-v41-gguf-cuda']}}
    path = write_config(root, config)
    with pytest.raises(parser.DeploymentConfigError, match='CUDA GGUF requires the linked GGML SDK'):
        parser.load_deployment(path)
    record['containerNativeBuild']['ggufCudaSdk'] = True
    _write_tiger_record(root, record)
    assert parser.load_deployment(path)['platform']['kind'] == 'slurm-apptainer'


def test_slurm_gguf_staging_configuration_is_scoped_to_inference(ops, deployment):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    config['platform']['gguf_shard_source'] = '/project/model-1017'
    with pytest.raises(parser.DeploymentConfigError, match='requires a GGUF inference deployment'):
        parser.load_deployment(write_config(root, config))
    configure_gguf_paths(config, root)
    config['requester']['limits'] = dict(max_source_bytes=1 << 20)
    record = json.loads((root / 'build-record.json').read_text())
    record['containerNativeBuild']['ggufMaterialIndex'] = True
    _write_tiger_record(root, record)
    config['storage']['scratch_root'] = '/project/shared-scratch'
    with pytest.raises(parser.DeploymentConfigError, match='allocation-local storage under /tmp'):
        parser.load_deployment(write_config(root, config))
    config['storage']['scratch_root'] = '/tmp/gguf-test-scratch'
    checked = parser.load_deployment(write_config(root, config))
    assert checked['platform']['gguf_shard_source'] == '/project/model-1017'
    assert 'gguf_shard_source' not in parser.preparation_deployment(config)['platform']


@pytest.mark.parametrize("gpu_count,gpu_type", [(0, "rtx_6000"), (1, "rtx_6000"), (1, None)])
def test_prepared_two_node_source_cache_config_enters_installed_slurm_schema(
        ops, deployment, monkeypatch, gpu_count, gpu_type):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    config["actors"] = [actor for actor in config["actors"] if actor["kind"] != "repo"]
    for actor in config["actors"]:
        actor["parameters"] = {}
    config["network"].pop("repo_service")
    cache = root / "source-cache"
    cache.mkdir()
    (cache / "cache-identity.json").write_text("{}")
    config["requester"]["model_input"] = dict(mode="source-cache", source_directory=str(cache),
                                              source_namespace="sha256:" + "c" * 64)
    gpu = {"count": gpu_count}
    if gpu_type is not None:
        gpu["type"] = gpu_type
    config["platform"]["slurm"]["gpu"] = gpu
    nodes = [dict(id=label, host="allocation-" + label, cpus=8, gpu_devices=["allocated:0"] * gpu_count,
                  nfd=dict(mode="managed", address="192.0.2." + str(index), port=16363,
                           socket="/remote/" + label + ".sock"))
             for index, label in enumerate(("stage-a", "stage-b"), 1)]
    monkeypatch.syspath_prepend(str(ROOT / "Experiments"))
    helper = runpy.run_path(str(ROOT / "Experiments/prepare-native-deployment.py"))
    helper["apply_slurm_placement"](config, dict(nodes=nodes, platform=config["platform"],
                                                 release=config["release"]))
    frozen = parser.load_deployment(write_config(root, config))
    providers = [actor for actor in frozen["actors"] if actor["kind"] == "provider"]
    assert frozen["platform"]["slurm"]["nodes"] == 2
    assert frozen["platform"]["slurm"]["gpu"] == gpu
    assert [actor["node"] for actor in providers] == ["stage-a", "stage-b"]
    assert all(actor["parameters"]["cache-compatibility-source-dir"] == str(cache) for actor in providers)
    assert all(actor["resources"]["gpu_devices"] == ["allocated:0"] * gpu_count for actor in providers)


@pytest.mark.parametrize('mutation, expected', [
    ('missing', 'missing fields build_record'),
    ('record', 'DIGEST_MISMATCH'),
    ('image', 'SIF_HASH_MISMATCH'),
    ('native', 'BOUNDARY_INVALID'),
    ('status', 'NOT_PASS'),
])
def test_tiger_configuration_requires_actual_image_provenance(ops, deployment, mutation, expected):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    record = json.loads((root / 'build-record.json').read_text())
    if mutation == 'missing':
        del config['platform']['build_record']
    elif mutation == 'image':
        original = (root / 'candidate.sif').read_bytes()
        (root / 'candidate.sif').write_bytes(b'x' * len(original))
    elif mutation == 'record':
        record['hostRole'] = 'host-native-builder'
        (root / 'build-record.json').write_text(json.dumps(record))
    else:
        if mutation == 'native':
            record['containerNativeBuild']['hostBinaryInputs'] = ['/host/native.so']
        else:
            record['status'] = 'FAILED'
        _write_tiger_record(root, record)
    with pytest.raises(parser.DeploymentConfigError, match=expected):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize('case, expected', [
    ('delivered-later', None), ('shared-missing', 'required input is unavailable'),
    ('outside-tmp', 'must be beneath /tmp'), ('bad-metadata', 'SIF_SIZE_MISMATCH'),
])
def test_tiger_accepts_deferred_sif_only_with_a_sealed_job_tmp_source(ops, deployment, case, expected):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    platform = config['platform']
    platform['sif'] = str(root / 'intake' / 'application.sif')
    if case != 'shared-missing':
        platform['sif_source'] = 'job-tmp'
    if case == 'outside-tmp':
        platform['sif'] = '/project/incorrect/application.sif'
    if case == 'bad-metadata':
        record = json.loads((root / 'build-record.json').read_text())
        record['sif']['bytes'] = 0
        _write_tiger_record(root, record)
    path = write_config(root, config)
    if expected:
        with pytest.raises(parser.DeploymentConfigError, match=expected):
            parser.load_deployment(path)
    else:
        normalized = parser.load_deployment(path)
        assert normalized['platform']['sif'] == platform['sif']
        assert normalized['platform']['sif_source'] == 'job-tmp'
        assert not Path(platform['sif']).exists()


def test_host_rejects_container_build_record(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config['platform']['build_record'] = 'build-record.json'
    with pytest.raises(parser.DeploymentConfigError, match='host cannot declare'):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize('reverse', [False, True])
def test_owned_credential_home_mounts_cannot_nest(ops, deployment, reverse):
    parser, _ = ops
    root, config = deployment
    first, second = config['actors'][:2]
    if reverse:
        first, second = second, first
    second['credential_home'] = first['credential_home'] + '/nested'
    (root / second['credential_home']).mkdir()
    with pytest.raises(parser.DeploymentConfigError, match='disjoint credential homes'):
        parser.load_deployment(write_config(root, config))


def test_tiger_distinct_nodes_can_use_same_node_local_credential_path(ops, deployment):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    node = copy.deepcopy(config['nodes'][0])
    node.update(id='second', host='allocation-node-1')
    node['nfd']['address'] = '192.0.2.2'
    config['nodes'].append(node)
    config['actors'][-1]['node'] = 'second'
    config['actors'][-1]['credential_home'] = config['actors'][0]['credential_home']
    result = parser.load_deployment(write_config(root, config))
    assert result['actors'][-1]['credential_home'] == result['actors'][0]['credential_home']
    assert result['actors'][-1]['node'] != result['actors'][0]['node']


def test_tiger_credential_home_cannot_alias_a_nested_linux_path(ops, deployment):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    config['actors'][1]['credential_home'] = '/' + config['actors'][0]['credential_home'] + '/nested'
    with pytest.raises(parser.DeploymentConfigError, match='node/runtime path must be absolute'):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize(('platform', 'path', 'error'), [
    ('host', '/var/tmp/test-actor-logs', 'requires slurm-apptainer'),
    ('slurm', 'actor-logs', 'node/runtime path must be absolute'),
    ('slurm', '/remote/evidence_root/logs', 'storage roots must be disjoint'),
    ('slurm', '/remote/credentials', 'output overlaps installed runtime or credentials'),
    ('slurm', '/var/tmp/test-actor-logs', 'Slurm storage must not use /var/tmp'),
    ('slurm', '/project/ndnsf-test/actor-logs', None),
])
def test_actor_log_root_is_an_explicit_disjoint_slurm_runtime_path(ops, deployment,
                                                                  platform, path, error):
    parser, _ = ops
    root, config = deployment
    if platform == 'slurm':
        _tiger_config(root, config)
    config['storage']['actor_log_root'] = path
    source = write_config(root, config)
    if error:
        with pytest.raises(parser.DeploymentConfigError, match=error):
            parser.load_deployment(source)
    else:
        assert parser.load_deployment(source)['storage']['actor_log_root'] == path


@pytest.fixture
def node_container(ops, deployment):
    parser, _ = ops
    root, raw = deployment
    (root / 'trust-root-registry-v1.json').write_text(json.dumps({
        'artifactPolicyAuthority': {'publicKeyPath': root.name + '/key.pem'}}))
    (root / 'credentials').chmod(0o700)
    for actor in raw['actors']:
        (root / actor['credential_home']).chmod(0o700)
        if actor['kind'] == 'provider':
            private = root / (actor['id'] + '-private.pem')
            private.write_text('isolated fixture private key')
            mapping = root / (actor['id'] + '-recipient.json')
            mapping.write_text(json.dumps({actor['identity']: str(private)}))
            actor['parameters'] = {'grant-authority-public-key': 'key.pem',
                                   'recipient-key-map': str(mapping)}
    for obj, key, name in (
            (raw['requester']['grant'], 'requester_private_key_file', 'requester-private.pem'),
            (raw['artifact_authority']['authority'], 'authority_private_key_file', 'issuer-private.pem'),
            (raw['artifact_authority']['authority'], 'content_key_file', 'content-key.bin')):
        (root / name).write_text('isolated private input')
        obj[key] = name
    socket_dir = root.parent / 'sockets' / hashlib.sha256(str(root).encode()).hexdigest()[:12]
    socket_dir.parent.mkdir(mode=0o700, exist_ok=True)
    socket_dir.mkdir(mode=0o700)
    raw['nodes'][0]['nfd']['socket'] = str(socket_dir / 'n')
    assert len(os.fsencode(raw['nodes'][0]['nfd']['socket'])) < 108
    config = parser.load_deployment(write_config(root, raw))
    tiger = _tiger_config(root, copy.deepcopy(raw))
    config['platform'] = tiger['platform']
    for key in ('sif', 'build_record'):
        config['platform'][key] = str(root / config['platform'][key])
    config['nodes'][0]['host'] = socket.gethostname()
    # This fixture executes a real host child rather than a Slurm CPU allocation.
    config['nodes'][0]['cpus'] = min(config['nodes'][0]['cpus'], len(os.sched_getaffinity(0)))
    resident_cpus = 1 + sum(actor['resources']['cpus'] for actor in config['actors']
                            if not actor['external'])
    if resident_cpus > config['nodes'][0]['cpus']:
        for actor in config['actors']:
            actor['resources']['allow_sharing'] = True
    evidence = root / 'operation'
    evidence.mkdir(mode=0o700)
    frozen = evidence / 'configuration.json'
    container = importlib.import_module('_spec217_ops.container')
    pool = evidence / 'nodes' / config['nodes'][0]['id']
    container.cluster._private_directory(pool)
    # Mount-only cases do not consume a native observation. GPU admission
    # cases replace this placeholder with the fully bound native event.
    container.cluster.write_json(pool / 'gpu-allocation.json', {})
    endpoint = socket.socket(socket.AF_UNIX)
    endpoint.bind(raw['nodes'][0]['nfd']['socket'])
    capture = root / 'captured.json'
    fake = root / 'apptainer'
    trust_response = root / 'trust-resource-response.bin'
    trust_response.write_bytes(trust_resource_bytes(config['security']['trust_schema']))
    fake.write_text('#!' + sys.executable + '\nimport json,os,sys,time\nfrom pathlib import Path\n'
                    'args=sys.argv[1:]\n'
                    'if "--trust-resources" in args:\n'
                    ' data=Path(' + repr(str(trust_response)) + ').read_bytes()\n'
                    ' if data==b"TIMEOUT": time.sleep(30)\n'
                    ' sys.stdout.buffer.write(data)\n'
                    ' raise SystemExit(0)\n'
                    'envfile=Path(args[args.index("--env-file")+1])\n'
                    'Path(' + repr(str(capture)) + ').write_text(json.dumps('
                    '{"argv":args,"envfile":envfile.read_text(),"host_env":dict(os.environ),'
                    '"cpu_affinity":sorted(os.sched_getaffinity(0))}))\n')
    fake.chmod(0o755)
    config['platform']['apptainer'] = str(fake)
    boot = 'b' * 32

    def freeze():
        frozen.write_text(json.dumps(config))
        frozen.chmod(0o600)
        digest = hashlib.sha256(json.dumps(config, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
        return ['--deployment', str(frozen), '--boot-id', boot, '--configuration-sha256', digest,
                '--release-sha256', hashlib.sha256(Path(config['release']['manifest']).read_bytes()).hexdigest()]

    def run(*extra, environment=None, workload=('/bin/true',), command_timeout=15):
        wrapper = container.SCRIPTS / 'run-container.sh'
        poison = root / 'poison/ndnsf_distributed_inference'
        poison.mkdir(parents=True, exist_ok=True)
        (poison / '__init__.py').write_text('raise RuntimeError("POISONED_CHECKOUT_IMPORTED")\n')
        installed_root = Path(parser.__file__).parents[2]
        env = dict(os.environ, PYTHONPATH=str(poison.parent),
                   PATH=str(installed_root.parents[2] / 'bin') + os.pathsep + os.defpath,
                   SLURM_JOB_ID='12345', SLURM_STEP_ID='3',
                   NDNSF_SIF_CACHE_DIR=str(root / 'image-cache'),
                   APPTAINERENV_LD_LIBRARY_PATH='/undeclared/host/libs',
                   SINGULARITYENV_HOME='/foreign/credentials')
        env.update(environment or {})
        command = ['sh', str(wrapper), *freeze(), *extra]
        if workload:
            command += ['--', *workload]
        return subprocess.run(command,
                              env=env, capture_output=True, text=True, timeout=command_timeout)
    try:
        yield config, container, frozen, capture, run
    finally:
        endpoint.close()


def test_container_exec_inherits_its_role_cpu_partition(node_container):
    config, container, frozen, capture, run = node_container
    actor = next(item for item in config['actors'] if item['id'] == 'p0')
    node = config['nodes'][0]
    expected = container.role_cpu_affinity(config, node, actor, None, os.sched_getaffinity(0))
    result = run('--actor', actor['id'])
    assert result.returncode == 0, result.stderr
    assert set(json.loads(capture.read_text())['cpu_affinity']) == expected
    proof = json.loads((frozen.parent / 'actors/p0/cpu-affinity.json').read_text())
    assert set(proof['bound_cpus']) == expected
    assert proof['boot_id'] == 'b' * 32 and proof['role_id'] == 'p0'


def test_actual_schema_probe_exposes_no_forwarder_credentials_or_gpu(node_container):
    config, _, frozen, _, run = node_container
    result = run('--actor', 'p0')
    assert result.returncode == 0, result.stderr
    proof = json.loads((frozen.parent / 'actors/p0/trust-resources.json').read_text())
    command = proof['command']
    assert '--no-home' in command and '--nv' not in command
    assert command.count('--bind') == 1
    schema = config['security']['trust_schema']
    assert command[command.index('--bind') + 1] == schema + ':' + schema + ':ro'
    assert config['nodes'][0]['nfd']['socket'] not in command
    assert all(actor['credential_home'] not in command for actor in config['actors'])


@pytest.mark.parametrize('foreign', [False, True])
def test_actual_wrapper_mounts_native_enumerated_files_read_only(node_container, foreign):
    config, _, frozen, capture, run = node_container
    schema = Path(config['security']['trust_schema'])
    anchor = frozen.parent.parent / 'public-anchor.cert'
    anchor.write_bytes(b'explicit native-output fixture, not a certificate oracle')
    if foreign:
        anchor = Path(config['requester']['grant']['requester_private_key_file'])
    (frozen.parent.parent / 'trust-resource-response.bin').write_bytes(
        trust_resource_bytes(schema, [(b'R', str(anchor))]))
    result = run('--actor', 'p0')
    if foreign:
        assert result.returncode != 0 and 'FOREIGN_CREDENTIAL_EXPOSURE' in result.stderr
        assert 'NDNSF_TRUST_RESOURCE_FAILURE=' in result.stderr
        assert not capture.exists()
    else:
        assert result.returncode == 0, result.stderr
        argv = json.loads(capture.read_text())['argv']
        assert str(anchor) + ':' + str(anchor) + ':ro' in argv
        assert str(anchor.parent) + ':' + str(anchor.parent) + ':ro' not in argv


@pytest.mark.parametrize('change', ['framing', 'timeout'])
def test_container_cli_preserves_failed_trust_probe_evidence(node_container, change):
    _, _, frozen, capture, run = node_container
    (frozen.parent.parent / 'trust-resource-response.bin').write_bytes(
        b'TIMEOUT' if change == 'timeout' else b'invalid native record')
    result = run('--actor', 'p0', '--timeout', '5', command_timeout=25)
    assert result.returncode != 0 and not capture.exists()
    line = next(item for item in result.stderr.splitlines()
                if item.startswith('NDNSF_TRUST_RESOURCE_FAILURE='))
    proof = json.loads(line.split('=', 1)[1])
    assert proof['cleanup'][0]['reaped'] and not proof['cleanup'][0]['forced']
    assert proof['command'][-2] == '--trust-resources'


def test_normalized_wrapper_scopes_actual_cpu_mounts_and_stages_exact_image(node_container):
    config, container, frozen, capture, run = node_container
    result = run('--actor', 'p0', environment={
        key: '/var/tmp/stale/' + key for key in ('TMPDIR', 'APPTAINER_TMPDIR',
                                               'APPTAINER_CACHEDIR', 'APPTAINER_WORKDIR')})
    assert result.returncode == 0, result.stderr
    item = json.loads(capture.read_text())
    argv = item['argv']
    assert '--cleanenv' in argv and '--containall' in argv and '--nv' not in argv
    assert argv[argv.index('--no-mount') + 1] == 'hostfs,bind-paths'
    binds = [argv[index + 1] for index, word in enumerate(argv) if word == '--bind']
    actor = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    assert actor['credential_home'] + ':' + actor['credential_home'] + ':rw' in binds
    for path in config['model'].values():
        assert path + ':' + path + ':ro' in binds
    for other in config['actors']:
        if other != actor:
            assert not any(other['credential_home'] in bind for bind in binds)
    assert not any(config['release']['prefix'] in bind for bind in binds)
    assert not any(key.startswith(('APPTAINERENV_', 'SINGULARITYENV_')) for key in item['host_env'])
    job_tmp = Path(f'/tmp/ndnsf-di-apptainer-{os.getuid()}-12345')
    assert item['host_env']['APPTAINER_TMPDIR'] == item['host_env']['TMPDIR'] == str(job_tmp / 'tmp')
    assert item['host_env']['APPTAINER_DISABLE_CACHE'] == 'true'
    assert 'APPTAINER_CACHEDIR' not in item['host_env']
    assert 'APPTAINER_WORKDIR' not in item['host_env']
    workdir = Path(argv[argv.index('--workdir') + 1])
    assert workdir.parent == Path(config['storage']['scratch_root']) / 'large-data'
    assert workdir.stat().st_mode & 0o7777 == 0o700
    assert job_tmp.stat().st_mode & 0o7777 == 0o700
    assert 'TMPDIR=/tmp\n' in item['envfile']
    assert 'CUDA_VISIBLE_DEVICES=\n' in item['envfile']
    assert 'NDNSF_DEPLOYMENT_ACTOR_ID=p0\n' in item['envfile']
    assert 'NDNSF_DI_MATERIAL_SCRATCH_DIR=/tmp\n' in item['envfile']
    assert Path(argv[-2]).read_bytes() == Path(config['platform']['sif']).read_bytes()
    assert any('SIF_STAGE_VERIFY_PASS' in path.read_text()
               for path in frozen.parent.glob('actors/p0/staging/*/*.log'))


def test_normalized_wrapper_rejects_prohibited_sif_cache_before_copy(node_container):
    _, _, _, capture, run = node_container
    result = run('--actor', 'p0', environment={'NDNSF_SIF_CACHE_DIR': '/var/tmp/ndnsf-forbidden'})
    assert result.returncode != 0
    assert 'SIF_CACHE_SYSTEM_TMP_FORBIDDEN' in result.stderr
    assert not capture.exists()


@pytest.mark.parametrize('actor_id', ['requester', 'repo'])
def test_native_large_data_directory_uses_owned_budgeted_disk(node_container, actor_id):
    config, container, frozen, capture, run = node_container
    if actor_id == 'repo':
        repo = copy.deepcopy(next(actor for actor in config['actors'] if actor['id'] == 'p0'))
        home = Path(repo['credential_home']).parent / actor_id
        container.cluster._private_directory(home)
        repo.update(id=actor_id, kind='repo', identity='/test/repo',
                    credential_home=str(home), parameters={})
        config['actors'] = [actor for actor in config['actors'] if actor['kind'] != 'repo'] + [repo]
        config['network']['repo_service'] = '/test/repo-service'
        # The extra real host child exceeds this fixture's six-CPU pool.
        for actor in config['actors']:
            actor['resources']['allow_sharing'] = True
    config['storage']['evidence_root'] = str(frozen.parent)
    result = run('--actor', actor_id)
    assert result.returncode == 0, result.stderr
    item = json.loads(capture.read_text())
    argv = item['argv']
    binds = [argv[index + 1] for index, word in enumerate(argv) if word == '--bind']
    evidence = frozen.parent / 'actors' / actor_id
    source = (Path(config['storage']['scratch_root']) / 'large-data' /
              hashlib.sha256(str(evidence).encode()).hexdigest())
    assert frozen.parent not in source.parents
    assert str(source) + ':/tmp/ndnsf-large-data:rw' in binds
    assert not any(bind.endswith(':/tmp:rw') for bind in binds)
    assert source.stat().st_uid == os.getuid() and source.stat().st_mode & 0o7777 == 0o700
    session = Path(argv[argv.index('--workdir') + 1])
    assert session.parent == source.parent and session != source
    assert session.stat().st_uid == os.getuid() and session.stat().st_mode & 0o7777 == 0o700
    assert 'NDNSF_REQUEST_LARGE_DATA_DIR=' not in item['envfile']
    assert 'NDNSF_DI_MATERIAL_SCRATCH_DIR=' not in item['envfile']
    before = container.cluster._check_budget(config)
    (source / 'publication.wire').write_bytes(b'x' * 1024)
    assert container.cluster._check_budget(config) == before + 1024
    (session / 'libc-spool').write_bytes(b'y' * 2048)
    assert container.cluster._check_budget(config) == before + 3072


@pytest.mark.parametrize('bad', ['symlink', 'file', 'mode'])
def test_large_data_source_rejects_unsafe_directory_before_staging(node_container, bad):
    config, container, frozen, capture, run = node_container
    evidence = frozen.parent / 'actors/requester'
    container.cluster._private_directory(evidence)
    source = (Path(config['storage']['scratch_root']) / 'large-data' /
              hashlib.sha256(str(evidence).encode()).hexdigest())
    container.cluster._private_directory(source.parent)
    if bad == 'symlink':
        source.symlink_to(frozen.parent.parent, target_is_directory=True)
    elif bad == 'file':
        source.write_bytes(b'preserve unrelated file')
    else:
        source.mkdir(mode=0o755)
        source.chmod(0o755)
    result = run('--actor', 'requester')
    assert result.returncode != 0
    assert not capture.exists()
    assert not (evidence / 'staging').exists()
    if bad == 'file':
        assert source.read_bytes() == b'preserve unrelated file'


@pytest.mark.parametrize('other', ['/tmp', '/tmp/ndnsf-large-data/input'])
def test_large_data_target_rejects_intersecting_mount_plan(node_container, other):
    config, container, frozen, _, _ = node_container
    actor = next(item for item in config['actors'] if item['id'] == 'requester')
    evidence = frozen.parent / 'actors/requester'
    with pytest.raises(container.cluster.ClusterError, match='CONTAINER_LARGE_DATA_TARGET_CONFLICT'):
        container._large_data_mount(config, actor, evidence,
                                    {evidence: 'rw', Path(other): 'ro'})
    assert not (evidence / 'large-data').exists()


def test_journal_parent_checks_new_large_data_target_before_staging(node_container, monkeypatch):
    config, container, frozen, _, _ = node_container
    config['requester']['conversation'] = {'journal': {
        'state_root': '/tmp', 'identity': 'owned-journal', 'keys': []}}
    actor = next(item for item in config['actors'] if item['id'] == 'requester')
    # Model container destinations outside /tmp. The host fixture's release,
    # credentials and evidence all live below /tmp, which would reject this
    # journal root before the newly planned large-data mount is considered.
    config['release']['prefix'] = '/opt/ndnsf-test-runtime'
    home = Path('/var/lib/ndnsf-test/credentials')
    evidence = Path('/var/lib/ndnsf-test/evidence')
    mounts = {evidence: 'rw', home: 'rw', Path('/tmp/owned-journal'): 'rw'}
    created = []
    monkeypatch.setattr(container.cluster, '_private_directory', created.append)
    monkeypatch.setenv('SLURM_JOB_ID', '12345')
    monkeypatch.setattr(container, 'load_frozen', lambda *a: config)
    monkeypatch.setattr(container, 'role_mounts', lambda *a, **kw: (
        'requester', home, evidence, mounts, set()))
    monkeypatch.setattr(container, 'stage_image', lambda *a, **kw: pytest.fail('staging reached'))
    args = SimpleNamespace(deployment=frozen, configuration_sha256='a' * 64,
                           boot_id='b' * 32, release_sha256='c' * 64,
                           actor='requester', management=None, node=None)
    with pytest.raises(container.cluster.ClusterError, match='CONTAINER_JOURNAL_PARENT_CONFLICT'):
        container.execute(args)
    assert created == [Path(config['storage']['scratch_root']) / 'large-data' /
                       hashlib.sha256(str(evidence).encode()).hexdigest()]


def test_provider_cache_default_uses_full_name_and_canonical_wire(ops, tmp_path):
    module = importlib.import_module('_spec217_ops.deployment_config')
    root = tmp_path / 'cache'
    first = module.provider_cache_path(root, '/site-a/provider')
    assert first == module.provider_cache_path(root, '/8=site-a/8=provider')
    assert first != module.provider_cache_path(root, '/site-b/provider')
    assert Path(first).parent == root
    assert not root.exists()


@pytest.mark.parametrize('explicit', [False, True])
def test_provider_cache_launch_and_mount_agree_after_actor_rename(node_container, explicit):
    config, container, frozen, capture, run = node_container
    cluster = importlib.import_module('_spec217_ops.cluster')
    actor = next(a for a in config['actors'] if a['kind'] == 'provider')
    directory = frozen.parent / 'rendered'
    directory.mkdir(mode=0o700)
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64)
    if explicit:
        actor['parameters']['artifact-cache-dir'] = str(frozen.parent.parent / 'explicit-cache')
    argv, _ = cluster._native_launch(config, actor, directory, state)
    expected = argv[argv.index('--artifact-cache-dir') + 1]
    old_actor_directory = Path(config['storage']['cache_root']) / actor['id']
    actor['id'] = 'renamed-provider-process'
    argv, _ = cluster._native_launch(config, actor, directory, state)
    assert argv[argv.index('--artifact-cache-dir') + 1] == expected
    container.cluster.write_json(frozen, config)
    mounts = container.role_mounts(config, frozen, actor)[3]
    assert mounts[Path(expected)] == 'rw'
    assert old_actor_directory not in mounts
    if explicit:
        assert expected == actor['parameters']['artifact-cache-dir']


def test_slurm_benchmark_mounts_follow_provider_launch(node_container):
    config, container, frozen, _, _ = node_container
    actor = next(a for a in config['actors'] if a['kind'] == 'provider')
    requester = next(a for a in config['actors'] if a['kind'] == 'requester')
    suite = frozen.parent.parent / 'compute-suite'
    store = frozen.parent.parent / 'compute-store'
    suite.mkdir()
    store.mkdir(mode=0o700)
    (suite / 'suite.json').write_bytes(b'{}')
    actor['parameters'].update({
        'selection-provisioned': True,
        'compute-benchmark': str(suite),
        'compute-benchmark-store': str(store),
        'compute-benchmark-digest': 'sha256:' + hashlib.sha256(b'{}').hexdigest()})
    container.cluster.write_json(frozen, config)
    mounts = container.role_mounts(config, frozen, actor)[3]
    assert mounts[suite] == 'ro'
    assert mounts[store] == 'rw'
    assert mounts[Path('/etc/machine-id')] == 'ro'
    others = container.role_mounts(config, frozen, requester)[3]
    assert {suite, store, Path('/etc/machine-id')}.isdisjoint(others)
    (suite / 'suite.json').unlink()
    suite.rmdir()
    with pytest.raises(container.cluster.ClusterError, match='INPUT_DIRECTORY_MISSING'):
        container.role_mounts(config, frozen, actor)


@pytest.mark.parametrize('selection_provisioned', [False, True])
def test_slurm_provider_mounts_model_files_only_for_fixed_startup(node_container,
                                                                selection_provisioned):
    config, container, frozen, _, _ = node_container
    actor = next(a for a in config['actors'] if a['kind'] == 'provider')
    actor['parameters']['selection-provisioned'] = selection_provisioned
    container.cluster.write_json(frozen, config)
    mounts = container.role_mounts(config, frozen, actor)[3]
    for path in config['model'].values():
        assert (Path(path) in mounts) is not selection_provisioned
    assert mounts[Path(actor['parameters']['grant-authority-public-key'])] == 'ro'
    assert mounts[Path(container.cluster.provider_cache_path(
        config['storage']['cache_root'], actor['identity']))] == 'rw'


def test_slurm_strata_mounts_provider_cache_read_only(node_container):
    config, container, frozen, _, _ = node_container
    actor = next(a for a in config['actors'] if a['kind'] == 'provider')
    cache = frozen.parent / 'strata-material'
    cache.mkdir()
    actor['parameters'].update({
        'selection-provisioned': True, 'gguf-strata-cache-root': str(cache),
        'offer-backend': 'gguf-strata-folder-cuda',
    })
    container.cluster.write_json(frozen, config)
    assert container.role_mounts(config, frozen, actor)[3][cache] == 'ro'


def test_strata_role_free_cache_binding(ops, deployment):
    parser, _ = ops
    root, config = deployment
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({'/test/p1': 'key.pem'}))
    (root / 'material').mkdir()
    provider = config['actors'][-1]
    node = next(n for n in config['nodes'] if n['id'] == provider['node'])
    params = provider['parameters'] = {
        'selection-provisioned': True, 'selection-offer-key-file': 'key.pem',
        'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json',
        'offer-backend': 'gguf-strata-folder-cuda'}
    node['gpu_devices'] = provider['resources']['gpu_devices'] = ['0']
    with pytest.raises(parser.DeploymentConfigError, match='gguf-strata-cache-root'):
        parser.load_deployment(write_config(root, config))
    params['gguf-strata-cache-root'] = 'material'
    native = parser.load_deployment(write_config(root, config))
    cluster = importlib.import_module('_spec217_ops.cluster')
    state = {'boot_id': uuid.uuid4().hex, 'configuration_sha256': 'a' * 64}
    argv, _ = cluster._native_launch(native, native['actors'][-1], root, state)
    assert argv[argv.index('--gguf-strata-cache-root') + 1] == str(root / 'material')
    params['offer-backend'] = 'onnxruntime-cuda'
    with pytest.raises(parser.DeploymentConfigError, match='gguf-strata-cache-root'):
        parser.load_deployment(write_config(root, config))


def test_slurm_gguf_chat_mounts_only_provider_runtime_and_cache(node_container):
    config, container, frozen, _, _ = node_container
    actor = next(a for a in config['actors'] if a['kind'] == 'provider')
    shared = frozen.parent
    runtime = shared / 'chat-runtime.json'
    executable = shared / 'llama-server'
    executable.write_text('test mount only')
    cache = shared / 'chat-cache'
    cache.mkdir()
    runtime.write_text(json.dumps({
        'schema': 'ndnsf-di-gguf-chat-runtime-v1',
        'cache_root': str(cache), 'executable': str(executable),
    }))
    actor['parameters'].update({
        'selection-provisioned': True, 'gguf-chat-runtime-config': str(runtime),
    })
    container.cluster.write_json(frozen, config)
    mounts = container.role_mounts(config, frozen, actor)[3]
    assert {path: mounts[path] for path in (runtime, executable, cache)} == {
        runtime: 'ro', executable: 'ro', cache: 'ro',
    }
    assert set(map(Path, config['model'].values())).isdisjoint(mounts)


@pytest.mark.parametrize('mode', ['source', 'publish-stored', 'stored'])
def test_stored_model_private_paths_have_only_requester_mounts(node_container, mode):
    config, container, frozen, capture, run = node_container
    private = frozen.parent.parent / 'stored-private'
    container.cluster._private_directory(private)
    handle = private / 'handle.json'
    handle.write_text('private model handle mount fixture')
    handle.chmod(0o600)
    model_input = dict(mode=mode, private_handle_file=str(handle))
    if mode in ('source', 'publish-stored'):
        model_input['preparation_state_file'] = str(private / 'preparation.json')
    if mode == 'publish-stored':
        config['operation'] = 'prepare'
        config['requester']['catalog']['publication'] = {'stored_part_material_bytes': 2 << 20}
        for key in ('grant', 'turns', 'conversation', 'offer_admission'):
            config['requester'].pop(key, None)
    config['requester']['model_input'] = model_input
    requester = next(a for a in config['actors'] if a['kind'] == 'requester')
    container.cluster.write_json(frozen, config)
    mounts = container.role_mounts(config, frozen, requester)[3]
    if mode == 'stored':
        assert mounts[handle] == 'ro'
        assert private not in mounts
    else:
        assert mounts[private] == 'rw'
    provider = next(a for a in config['actors'] if a['kind'] == 'provider')
    provider_mounts = container.role_mounts(config, frozen, provider)[3]
    assert not any(container._contains(path, handle) for path in provider_mounts)
    if mode == 'publish-stored':
        part_state = private / 'preparation.json.part-1'
        part_state.write_text('private part journal fixture')
        part_state.chmod(0o600)
        provider['parameters']['selection-offer-key-file'] = str(part_state)
        container.cluster.write_json(frozen, config)
        with pytest.raises(container.cluster.ClusterError, match='CONTAINER_FOREIGN_CREDENTIAL_EXPOSURE'):
            container.role_mounts(config, frozen, provider)


def _slurm_wan_requester(root, config):
    requester = config['requester']
    requester.pop('turns')
    model_cache = root / 'wan-cache'
    model_cache.mkdir(mode=0o700)
    (model_cache / 'objects').mkdir(mode=0o700)
    (model_cache / 'cache-identity.json').write_text('{}')
    components = root / 'wan-components'
    components.mkdir(mode=0o700)
    requester['model_input'] = dict(mode='source-cache', source_directory=str(model_cache),
                                    source_namespace='sha256:' + 'a' * 64)
    for field in ('file', 'initializer_file'):
        requester['catalog']['source'].pop(field, None)
    config['actors'] = [actor for actor in config['actors'] if actor['kind'] != 'repo']
    config['network'].pop('repo_service', None)
    tokenizer = components / 'tokenizer.json'
    tokenizer.write_text('{}')
    requester.update(test_only=True, test_wan_fixture_trace=True,
                     test_wan_fixture_trace_max_bytes=1 << 20)
    requester['wan_generation'] = dict(
        denoiser_config_file=str(components / 'dit.json'),
        decoder_config_file=str(components / 'vae.json'),
        output_directory=str(root / 'wan-output' / 'clip'),
        tokenizer={'file': str(tokenizer)})
    for name in ('dit', 'vae'):
        component = {
            'schema': 'ndnsf-di-native-requester-v1', 'core': {}, 'grant': requester['grant'],
            'model_input': {'mode': 'source'}, 'catalog': {'source': {}},
        }
        (components / (name + '.json')).write_text(json.dumps(component))
    return requester


def test_workstation_wan_trace_binds_only_local_cpu_provider_cache(ops, deployment):
    parser, _ = ops
    root, config = deployment
    requester = _slurm_wan_requester(root, config)
    config['nodes'][0]['nfd']['mode'] = 'external'
    local_provider = next(actor for actor in config['actors'] if actor['kind'] == 'provider')
    local_provider.setdefault('parameters', {})['offer-backend'] = 'onnxruntime-cpu'
    config['actors'].append(dict(id='tiger-provider', kind='provider', identity='/test/cuda',
                                 external=True))
    config['security'].pop('controller_policy')
    config['artifact_authority'] = {}
    for key in ('denoiser_config_file', 'decoder_config_file'):
        path = Path(requester['wan_generation'][key])
        component = json.loads(path.read_bytes())
        for field in ('requester_private_key_file', 'authority_public_key_file'):
            component['grant'][field] = str(root / component['grant'][field])
        path.write_text(json.dumps(component))
    for actor in config['actors']:
        if actor['kind'] in ('controller', 'artifact-authority'):
            for field in ('node', 'credential_home', 'resources', 'parameters', 'file_keyring'):
                actor.pop(field, None)
            actor['external'] = True
    frozen = parser.load_deployment(write_config(root, config))
    provider = next(actor for actor in frozen['actors'] if actor['id'] == local_provider['id'])
    remote = next(actor for actor in frozen['actors'] if actor['id'] == 'tiger-provider')
    assert provider['parameters']['cache-compatibility-source-dir'] == (
        requester['model_input']['source_directory'])
    assert provider['resources']['gpu_devices'] == []
    assert set(remote) == {'id', 'kind', 'identity', 'external'}
    assert frozen['requester']['test_wan_fixture_trace'] is True


@pytest.mark.parametrize('mutation, message', [
    (None, ''),
    ('other-key', 'must use the managed Requester private key'),
    ('trace', 'and test_only=true'),
    ('barrier', 'experiment harness field requires explicit MiniNDN'),
])
def test_slurm_wan_admits_only_scoped_experiment_inputs(ops, deployment, mutation, message):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    requester = _slurm_wan_requester(root, config)
    if mutation == 'other-key':
        path = Path(requester['wan_generation']['decoder_config_file'])
        component = json.loads(path.read_text())
        component['grant']['requester_private_key_file'] = '/remote/fake-private.pem'
        path.write_text(json.dumps(component))
    elif mutation == 'trace':
        requester.pop('test_only')
    elif mutation == 'barrier':
        requester['test_stream_barrier'] = {}
    path = write_config(root, config)
    if message:
        with pytest.raises(parser.DeploymentConfigError, match=message):
            parser.load_deployment(path)
        return
    frozen = parser.load_deployment(path)
    assert frozen['requester']['test_wan_fixture_trace']
    assert all(actor['parameters']['enable-segment-manifest'] is True
               for actor in frozen['actors'] if actor['kind'] == 'provider')


@pytest.mark.parametrize('mutation, message', [
    (None, ''),
    ('missing', 'CONTAINER_INPUT_FILE_MISSING'),
    ('overlap', 'CONTAINER_WRITABLE_INPUT_OVERLAP'),
])
def test_container_mounts_wan_component_inputs_and_clip_parent(node_container, mutation, message):
    config, container, frozen, _, _ = node_container
    root = frozen.parent.parent
    requester = _slurm_wan_requester(root, config)
    wan = requester['wan_generation']
    decoder = Path(wan['decoder_config_file'])
    component = json.loads(decoder.read_text())
    component['grant']['requester_private_key_file'] = '../requester-private.pem'
    component['core'] = {'trust_schema_file': '../trust.conf'}
    decoder.write_text(json.dumps(component))
    if mutation == 'missing':
        decoder.unlink()
    elif mutation == 'overlap':
        wan['output_directory'] = str(decoder.parent / 'clip')
    container.cluster.write_json(frozen, config)
    actor = next(a for a in config['actors'] if a['kind'] == 'requester')
    if message:
        with pytest.raises(container.cluster.ClusterError, match=message):
            container.role_mounts(config, frozen, actor)
        return
    mounts = container.role_mounts(config, frozen, actor)[3]
    assert all(mounts[Path(path)] == 'ro' for path in (
        wan['denoiser_config_file'], wan['decoder_config_file'], wan['tokenizer']['file']))
    output = Path(wan['output_directory'])
    assert mounts[output.parent] == 'rw' and not output.exists()


def test_retained_slurm_wan_clip_binds_job_scratch_for_requester(node_container):
    config, container, frozen, _, _ = node_container
    requester = _slurm_wan_requester(frozen.parent.parent, config)
    destination = Path('/project/fixture/retained-wan/clip')
    requester['wan_generation']['output_directory'] = str(destination)
    container.cluster.write_json(frozen, config)
    actor = next(a for a in config['actors'] if a['kind'] == 'requester')
    _, _, evidence, mounts, _ = container.role_mounts(config, frozen, actor)
    runtime = evidence / 'runtime' / config['deployment_id']
    staging = container.cluster._wan_clip_path(config, runtime)
    assert Path(config['storage']['scratch_root']) in staging.parents
    assert mounts[staging.parent] == 'rw'
    assert not any(path == destination.parent or path in destination.parents for path in mounts)
    other = container.cluster._wan_clip_path(config, runtime.with_name('different-operation'))
    assert staging != other


@pytest.mark.parametrize('failure, message', [
    (None, None),
    ('missing', 'INCOMPLETE_OR_OVER_BUDGET'),
    ('oversized', 'INCOMPLETE_OR_OVER_BUDGET'),
    ('symlink', 'MEMBER_INVALID'),
    ('exists', 'DESTINATION_EXISTS'),
    ('io', 'ARCHIVE_IO.*quota'),
    ('cancel', 'fixture cancelled'),
])
def test_wan_clip_archive_retains_exact_bytes_or_no_clip(ops, tmp_path, monkeypatch, failure, message):
    node = importlib.import_module('_spec217_ops.node')
    source = tmp_path / 'native'
    source.mkdir()
    destination = tmp_path / 'archive' / 'clip'
    destination.parent.mkdir()
    inputs = {'frames.rgb24': b'RGB', 'manifest.json': b'{"frames":1}',
              'trace-0.bundle': b'raw-tensor'}
    for name, content in inputs.items():
        (source / name).write_bytes(content)
    limit = 8192

    def guard():
        if failure == 'cancel':
            raise node.cluster.ClusterError('fixture cancelled')

    if failure == 'missing':
        (source / 'manifest.json').unlink()
    elif failure == 'oversized':
        limit = 1
    elif failure == 'symlink':
        (source / 'trace-0.bundle').unlink()
        (source / 'trace-0.bundle').symlink_to(source / 'frames.rgb24')
    elif failure == 'exists':
        destination.mkdir()
        (destination / 'marker').write_bytes(b'keep previous clip')
    elif failure == 'io':
        def fsync(_fd):
            raise OSError(122, 'Disk quota exceeded')

        monkeypatch.setattr(node.os, 'fsync', fsync)

    if failure:
        with pytest.raises(node.cluster.ClusterError, match=message):
            node._archive_wan_clip(source, destination, limit, guard)
        if failure == 'exists':
            assert (destination / 'marker').read_bytes() == b'keep previous clip'
        else:
            assert not destination.exists()
        assert not list(destination.parent.glob('.wan-archive-*'))
        return

    receipt = node._archive_wan_clip(source, destination, limit, guard)
    assert receipt == {'path': str(destination), 'bytes': sum(map(len, inputs.values())),
                       'files': 3, 'manifest_sha256': 'sha256:' +
                       hashlib.sha256(inputs['manifest.json']).hexdigest()}
    assert {p.name: p.read_bytes() for p in destination.iterdir()} == inputs
    assert {p.name: p.read_bytes() for p in source.iterdir()} == inputs


@pytest.mark.parametrize('over_budget', [False, True])
def test_wan_requester_completes_only_after_clip_is_retained(node_container, monkeypatch, over_budget):
    config, container, frozen, _, _ = node_container
    requester = _slurm_wan_requester(frozen.parent.parent, config)
    destination = Path(requester['wan_generation']['output_directory'])
    staged = frozen.parent.parent / 'job-scratch' / 'clip'
    args = _role_args(config, frozen, timeout=3)
    container.cluster.write_json(frozen, config)
    _role_environment(monkeypatch, args, 'requester')
    node = importlib.import_module('_spec217_ops.node')
    monkeypatch.setattr(node, '_identity', lambda *a, **kw: None)
    monkeypatch.setattr(container.cluster, '_wan_clip_path', lambda *a: staged)
    original = container.cluster._native_launch
    frames = 'abc'

    def launch(current, actor, root, state, **kwargs):
        argv, env = original(current, actor, root, state, **kwargs)
        assert not destination.exists()
        code = """
from pathlib import Path
import json
import sys
import time

configuration = json.loads(Path(sys.argv[1]).read_text())
clip = Path(configuration['wan_generation']['output_directory'])
clip.mkdir()
(clip / 'manifest.json').write_text('{}')
(clip / 'frames.rgb24').write_text(sys.argv[2])
time.sleep(0.1)
"""
        return [sys.executable, '-c', code, argv[argv.index('--config') + 1], frames], env

    if over_budget:
        archive = node._archive_wan_clip
        monkeypatch.setattr(node, '_archive_wan_clip',
                            lambda source, target, _, guard: archive(source, target, 1, guard))
    monkeypatch.setattr(container.cluster, '_native_launch', launch)
    receipt = node.run_role(args)
    assert receipt['status'] == 'STOPPED' and receipt['exit_code'] == 0, receipt
    assert all(row['status'] == 'ZERO' for row in receipt['cleanup'])
    assert (staged / 'frames.rgb24').read_text() == frames
    if over_budget:
        assert receipt['execution'] == 'FAILED'
        assert receipt['failure'] == 'WAN_CLIP_ARCHIVE_INCOMPLETE_OR_OVER_BUDGET'
        assert 'wan_clip_archive' not in receipt and not destination.exists()
    else:
        assert receipt['execution'] == 'COMPLETE' and receipt['failure'] is None
        assert receipt['wan_clip_archive']['path'] == str(destination)
        assert (destination / 'frames.rgb24').read_text() == frames


def test_container_mounts_only_the_current_actors_file_keyring(node_container):
    config, container, frozen, _, _ = node_container
    rings = {}
    for kind in ('controller', 'requester'):
        ring = frozen.parent.parent / (kind + '.ring')
        ring.write_text('test path fixture')
        ring.chmod(0o600)
        rings[kind] = ring
        next(a for a in config['actors'] if a['kind'] == kind)['file_keyring'] = str(ring)
    container.cluster.write_json(frozen, config)
    for kind in ('controller', 'requester', 'provider'):
        actor = next(a for a in config['actors'] if a['kind'] == kind)
        mounts = container.role_mounts(config, frozen, actor)[3]
        for owner, ring in rings.items():
            if owner == kind:
                assert mounts[ring] == 'ro'
            else:
                assert not any(container._contains(path, ring) for path in mounts)


def test_container_mounts_recovery_directory_only_for_controller(node_container):
    config, container, frozen, _, _ = node_container
    directory = frozen.parent.parent / 'controller-recovery'
    directory.mkdir(mode=0o700)
    checkpoint = directory / 'pending.record'
    config['security']['controller_recovery_checkpoint'] = str(checkpoint)
    container.cluster.write_json(frozen, config)
    for role in ('controller', 'requester', 'provider', 'repo'):
        actor = next(a for a in config['actors'] if a['kind'] == role)
        mounts = container.role_mounts(config, frozen, actor)[3]
        if role == 'controller':
            assert mounts[directory] == 'rw'
        else:
            assert not any(container._contains(path, checkpoint) for path in mounts)
    assert not checkpoint.exists()


def test_source_ready_mounts_do_not_require_absent_native_source(node_container):
    config, container, frozen, _, _ = node_container
    source = config['requester']['catalog']['source']
    absent = frozen.parent.parent / 'absent-source-model.onnx'
    source['file'] = str(absent)
    actor = next(a for a in config['actors'] if a['kind'] == 'requester')
    container.cluster.write_json(frozen, config)
    mounts = container.role_mounts(config, frozen, actor)[3]
    assert absent not in mounts
    assert not absent.exists()


def test_controller_signer_handoff_is_mounted_read_only_for_controller(node_container):
    config, container, frozen, _, _ = node_container
    handoff = frozen.parent.parent / 'controller-signer-handoff.ndn'
    handoff.write_bytes(b'opaque-native-handoff')
    controller = next(a for a in config['actors'] if a['kind'] == 'controller')
    controller.setdefault('parameters', {})['signer-handoff-file'] = str(handoff)
    container.cluster.write_json(frozen, config)
    assert container.role_mounts(config, frozen, controller)[3][handoff] == 'ro'
    for kind in ('requester', 'provider', 'repo'):
        actor = next(a for a in config['actors'] if a['kind'] == kind)
        mounts = container.role_mounts(config, frozen, actor)[3]
        assert not any(container._contains(path, handoff) for path in mounts)


def test_authority_mounts_each_registered_requester_public_key(node_container):
    config, container, frozen, capture, run = node_container
    key = frozen.parent.parent / 'additional-requester-public.pem'
    key.write_text('public key mount fixture')
    authority = config['artifact_authority']['authority']
    authority.pop('requester_public_key_file', None)
    authority['requester_public_key_files'] = {'/test/requester': str(key)}
    actor = next(a for a in config['actors'] if a['kind'] == 'artifact-authority')
    container.cluster.write_json(frozen, config)
    mounts = container.role_mounts(config, frozen, actor)[3]
    assert mounts[key] == 'ro'


def test_requester_journal_mount_preserves_state_and_hides_other_identities(node_container):
    config, container, frozen, capture, run = node_container
    root = frozen.parent.parent / 'conversation-journals'
    identity = root / 'requester'
    container.cluster._private_directory(identity)
    sibling = root / 'another-identity'
    container.cluster._private_directory(sibling)
    files = [identity / 'journal.jsonl', sibling / 'journal.jsonl']
    for path in files:
        path.write_bytes(b'original native journal bytes')
        path.chmod(0o600)
    original = [(path.stat().st_dev, path.stat().st_ino, path.read_bytes()) for path in files]
    key_file = root.parent / 'conversation.key'
    key_file.write_bytes(b'k' * 32)
    key_file.chmod(0o600)
    digest = 'sha256:' + 'a' * 64
    config['requester']['request']['security_policy_digest'] = digest
    config['requester']['conversation'] = {
        'schema': 'ndnsf-di-native-conversation-v1',
        'journal': {'state_root': str(root), 'identity': 'requester',
                    'keys': [{'id': 'active', 'file': str(key_file)}]},
        'owner': {'requester_identity': config['requester']['core']['requester_identity'],
                  'service_name': config['network']['service'],
                  'security_domain_digest': digest}}
    result = run('--actor', 'requester')
    assert result.returncode == 0, result.stderr
    argv = json.loads(capture.read_text())['argv']
    binds = [argv[index + 1] for index, word in enumerate(argv) if word == '--bind']
    source = frozen.parent / 'actors/requester/journal-parent'
    parent_bind = str(source) + ':' + str(root) + ':ro'
    child_bind = str(identity) + ':' + str(identity) + ':rw'
    assert binds.index(parent_bind) < binds.index(child_bind)
    assert not any(bind.startswith(str(root) + ':') for bind in binds)
    assert list(source.iterdir()) == [source / 'requester']
    assert list((source / 'requester').iterdir()) == []
    assert source.stat().st_mode & 0o7777 == 0o700
    assert (source / 'requester').stat().st_mode & 0o7777 == 0o700
    assert [(path.stat().st_dev, path.stat().st_ino, path.read_bytes())
            for path in files] == original


@pytest.mark.parametrize('bad', ['symlink', 'mode', 'extra-entry', 'nonempty', 'conflict'])
def test_requester_journal_parent_rejects_unsafe_plan_before_staging(node_container, bad):
    config, container, frozen, capture, run = node_container
    root = frozen.parent if bad == 'conflict' else frozen.parent.parent / 'conversation-journals'
    config['requester']['conversation'] = {'journal': {
        'state_root': str(root), 'identity': 'requester', 'keys': []}}
    source = frozen.parent / 'actors/requester/journal-parent'
    container.cluster._private_directory(source)
    if bad == 'symlink':
        (source / 'requester').symlink_to(frozen.parent.parent, target_is_directory=True)
    elif bad == 'mode':
        source.chmod(0o755)
    elif bad == 'extra-entry':
        (source / 'unexpected').write_bytes(b'do not expose')
    elif bad == 'nonempty':
        container.cluster._private_directory(source / 'requester')
        (source / 'requester/unexpected').write_bytes(b'do not expose')
    result = run('--actor', 'requester')
    assert result.returncode != 0
    assert not capture.exists()
    assert not (frozen.parent / 'actors/requester/staging').exists()
    if bad == 'conflict':
        assert 'CONTAINER_JOURNAL_PARENT_CONFLICT' in result.stderr


def test_requester_journal_parent_cannot_mask_image_runtime(node_container):
    config, container, frozen, _, _ = node_container
    root = Path(config['release']['prefix']).parent
    config['requester']['conversation'] = {'journal': {
        'state_root': str(root), 'identity': 'requester', 'keys': []}}
    actor = next(item for item in config['actors'] if item['id'] == 'requester')
    evidence = frozen.parent / 'actors/requester'
    with pytest.raises(container.cluster.ClusterError, match='CONTAINER_RUNTIME_OVERLAY_FORBIDDEN'):
        container._journal_root_mount(config, actor, evidence, {root / 'requester': 'rw'})
    assert not (evidence / 'journal-parent').exists()


@pytest.mark.parametrize('existing', [False, True])
def test_requester_repo_mounts_keep_native_sidecar_inode_and_contents(node_container, existing):
    config, container, frozen, capture, run = node_container
    parent = Path(config['storage']['repo_root'])
    parent.mkdir(mode=0o700)
    paths = [parent / 'canonical']
    for key, path in zip(('repository',), paths):
        config['requester'][key] = {'path': str(path), 'max_bytes': 1024}
    first = Path(str(paths[0]) + '.authority.lock')
    if existing:
        first.write_bytes(b'previous native owner\n')
        first.chmod(0o600)
        identity = (first.stat().st_dev, first.stat().st_ino)
    result = run('--actor', 'requester')
    assert result.returncode == 0, result.stderr
    argv = json.loads(capture.read_text())['argv']
    binds = [argv[index + 1] for index, word in enumerate(argv) if word == '--bind']
    assert str(parent) + ':' + str(parent) + ':rw' not in binds
    for path in paths:
        lock = Path(str(path) + '.authority.lock')
        assert str(path) + ':' + str(path) + ':rw' in binds
        assert str(lock) + ':' + str(lock) + ':rw' in binds
        assert lock.stat().st_mode & 0o777 == 0o600
        assert lock.stat().st_uid == os.getuid() and lock.stat().st_nlink == 1
    if existing:
        assert first.read_bytes() == b'previous native owner\n'
        assert (first.stat().st_dev, first.stat().st_ino) == identity
    else:
        assert first.read_bytes() == b''


@pytest.mark.parametrize('bad', ['symlink', 'hardlink', 'directory', 'mode', 'owner'])
def test_requester_repo_lock_admission_precedes_any_creation(node_container, monkeypatch, bad):
    config, container, frozen, capture, run = node_container
    parent = frozen.parent / 'locks'
    parent.mkdir(mode=0o700)
    absent = parent / 'a.authority.lock'
    invalid = parent / 'b.authority.lock'
    if bad == 'directory':
        invalid.mkdir(mode=0o700)
    elif bad == 'symlink':
        original = parent / 'original'
        original.write_bytes(b'preserve original')
        invalid.symlink_to(original)
    else:
        invalid.write_bytes(b'preserve native owner')
        invalid.chmod(0o600)
        if bad == 'hardlink':
            os.link(invalid, parent / 'alias')
        elif bad == 'mode':
            invalid.chmod(0o644)
        elif bad == 'owner':
            uid = os.getuid()
            monkeypatch.setattr(container.os, 'getuid', lambda: uid + 1)
    with pytest.raises(container.cluster.ClusterError, match='CONTAINER_.*INVALID'):
        container._prepare_repository_locks({absent, invalid})
    assert not absent.exists()
    if bad not in ('directory', 'symlink'):
        assert invalid.read_bytes() == b'preserve native owner'
    if bad == 'symlink':
        assert original.read_bytes() == b'preserve original'


@pytest.mark.parametrize('bad', ['foreign-home', 'readonly-input'])
def test_requester_repo_locks_wait_for_complete_mount_admission(node_container, bad):
    config, container, frozen, capture, run = node_container
    parent = Path(config['storage']['repo_root'])
    parent.mkdir(mode=0o700)
    first = parent / 'canonical'
    config['requester']['repository'] = {'path': str(first), 'max_bytes': 1024}
    lock = Path(str(first) + '.authority.lock')
    if bad == 'foreign-home':
        foreign = next(actor for actor in config['actors'] if actor['id'] == 'p0')
        config['requester']['encrypted_repository'] = {
            'path': str(Path(foreign['credential_home']) / 'store'), 'max_bytes': 1024}
        expected = 'CONTAINER_FOREIGN_CREDENTIAL_EXPOSURE'
    else:
        lock.write_bytes(b'read-only declared input')
        lock.chmod(0o600)
        config['requester']['catalog']['source']['file'] = str(lock)
        expected = 'CONTAINER_BIND_MODE_CONFLICT'
    result = run('--actor', 'requester')
    assert result.returncode != 0 and expected in result.stderr
    assert not capture.exists()
    if bad == 'foreign-home':
        assert not lock.exists()
    else:
        assert lock.read_bytes() == b'read-only declared input'


def test_separate_source_cache_resolves_and_cannot_overwrite_inputs(ops, deployment):
    parser, _ = ops
    base, config = deployment
    config['requester']['repository'] = {
        'path': 'repo_root/canonical', 'source_cache_path': 'scratch_root/raw-source'}
    native = parser.load_deployment(write_config(base, config))
    assert native['requester']['repository']['source_cache_path'] == str(
        base / 'scratch_root/raw-source')
    config['requester']['repository']['source_cache_path'] = '.'
    with pytest.raises(parser.DeploymentConfigError, match='output overlaps protected input'):
        parser.load_deployment(write_config(base, config))


@pytest.mark.parametrize('foreign', [False, True])
def test_container_source_cache_mount(node_container, foreign):
    config, _, frozen, capture, run = node_container
    cache = Path(config['storage']['scratch_root']) / 'raw-source'
    if foreign:
        cache = Path(next(a for a in config['actors'] if a['id'] == 'p0')['credential_home'])
    config['requester']['repository'] = {
        'path': str(Path(config['storage']['repo_root']) / 'canonical'),
        'source_cache_path': str(cache), 'max_bytes': 1024}
    result = run('--actor', 'requester')
    if foreign:
        assert result.returncode != 0 and 'FOREIGN_CREDENTIAL_EXPOSURE' in result.stderr
        assert not capture.exists()
    else:
        assert result.returncode == 0, result.stderr
        argv = json.loads(capture.read_text())['argv']
        assert str(cache) + ':' + str(cache) + ':rw' in argv


def test_normalized_wrapper_scopes_multigpu_by_ordered_admitted_uuids(node_container):
    config, container, frozen, capture, run = node_container
    next(actor for actor in config['actors'] if actor['id'] == 'p0')['resources']['gpu_devices'] = ['allocated:1', 'allocated:0']
    config['nodes'][0]['gpu_devices'] = ['allocated:0', 'allocated:1']
    config['platform']['slurm']['gpu']['count'] = 2
    _write_node_gpu_observation(config, container, frozen)
    result = run('--actor', 'p0', environment={'CUDA_VISIBLE_DEVICES': '5,7', 'SLURM_STEP_GPUS': '5,7'})
    assert result.returncode == 0, result.stderr
    item = json.loads(capture.read_text())
    assert '--nv' in item['argv']
    assert 'CUDA_VISIBLE_DEVICES=GPU-1111-abcd,GPU-3333-abcd\n' in item['envfile']
    assert 'SLURM_STEP_GPUS=5,7\n' in item['envfile']


def test_normalized_wrapper_accepts_own_recipient_name_text_alias(node_container):
    config, _, _, capture, run = node_container
    actor = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    path = Path(actor['parameters']['recipient-key-map'])
    original = json.loads(path.read_text())
    path.write_text(json.dumps({'/8=test/8=p0': original[actor['identity']]}))
    result = run('--actor', 'p0')
    assert result.returncode == 0, result.stderr
    assert capture.exists()


def test_node_staging_timeout_closes_real_shell_and_worker(node_container, monkeypatch):
    config, container, frozen, _, _ = node_container
    helper_root = frozen.parent / 'controlled-helper'
    helper_root.mkdir(mode=0o700)
    shutil.copy2(container.SCRIPTS / 'validate-local-sif-build-record.py', helper_root)
    pid_file = helper_root / 'worker.pid'
    (helper_root / 'stage-sif.sh').write_text(
        '#!/bin/sh\nsleep 60 &\nchild=$!\n'
        'trap \'kill "$child" 2>/dev/null; wait "$child"; exit 143\' TERM\n'
        'printf "%s\\n" "$child" > ' + str(pid_file) + '\nwait "$child"\n')
    monkeypatch.setattr(container, 'SCRIPTS', helper_root)
    actor = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    evidence = frozen.parent / 'actors/p0'
    container.cluster._private_directory(evidence)
    args = SimpleNamespace(boot_id='b' * 32, configuration_sha256='a' * 64, timeout=0.3)
    with pytest.raises(subprocess.TimeoutExpired):
        container.stage_image(config, args, evidence, actor['credential_home'],
                              actor['id'], config['nodes'][0]['nfd']['socket'])
    state = json.loads((evidence / 'staging' / config['deployment_id'] / 'state.json').read_text())
    assert state['status'] == 'STOPPED'
    assert state['cleanup'][0]['status'] == 'ZERO'
    assert not Path('/proc', pid_file.read_text().strip()).exists()
    assert container.cluster.owned_state(state['launches'][0]['proof']) == 'EXITED'


@pytest.mark.parametrize('case, expected', [
    ('arrival', None), ('missing', 'SIF_STAGE_TIMEOUT'),
    ('wrong-size', 'SIF_JOB_TMP_SOURCE_SIZE_MISMATCH'), ('wrong-bytes', 'SIF_DIGEST_MISMATCH'),
])
def test_node_only_stages_exact_sif_after_job_tmp_arrival(node_container, monkeypatch, case, expected):
    config, container, frozen, _, _ = node_container
    platform = config['platform']
    original = Path(platform['sif']).read_bytes()
    incoming = frozen.parent / 'intake' / 'application.sif'
    incoming.parent.mkdir(mode=0o700)
    platform.update(sif=str(incoming), sif_source='job-tmp')
    monkeypatch.setenv('SLURM_JOB_ID', '12345')
    monkeypatch.setenv('NDNSF_SIF_CACHE_DIR', str(frozen.parent / 'image-cache'))
    actor = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    evidence = frozen.parent / 'actors/p0'
    container.cluster._private_directory(evidence)
    args = SimpleNamespace(boot_id='b' * 32, configuration_sha256='a' * 64,
                           timeout=0.1 if case == 'missing' else 3)
    if case == 'wrong-size':
        incoming.write_bytes(original + b'extra')
    elif case == 'wrong-bytes':
        incoming.write_bytes(bytes(byte ^ 0xff for byte in original))
    elif case == 'arrival':
        partial = incoming.with_suffix('.partial')
        partial.write_bytes(original)
        real_sleep = container.time.sleep

        def deliver_on_wait(seconds):
            if partial.exists():
                partial.rename(incoming)
            real_sleep(seconds)

        monkeypatch.setattr(container.time, 'sleep', deliver_on_wait)

    def stage_image():
        return container.stage_image(config, args, evidence, actor['credential_home'],
                                     actor['id'], config['nodes'][0]['nfd']['socket'])

    if expected:
        with pytest.raises(container.cluster.ClusterError, match=expected):
            stage_image()
    else:
        assert Path(stage_image()).read_bytes() == original
    state = json.loads((evidence / 'staging' / config['deployment_id'] / 'state.json').read_text())
    assert state['status'] == 'STOPPED'
    assert bool(state['launches']) == (case in ('arrival', 'wrong-bytes'))
    assert all(row['status'] == 'ZERO' for row in state['cleanup'])


@pytest.mark.parametrize('status', ['STARTING', 'UNKNOWN', 'lock-held'])
def test_node_staging_preserves_prior_ownership_and_operation_lock(node_container, monkeypatch, status):
    config, container, frozen, _, _ = node_container
    actor = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    evidence = frozen.parent / 'actors/p0'
    root = evidence / 'staging' / config['deployment_id']
    container.cluster._private_directory(root)
    args = SimpleNamespace(boot_id='b' * 32, configuration_sha256='a' * 64, timeout=0.3)
    old = {'schema': 'ndnsf-di-host-operation-v1', 'deployment_id': config['deployment_id'],
           'boot_id': args.boot_id, 'configuration_sha256': args.configuration_sha256,
           'evidence_root': str(root), 'status': 'UNKNOWN' if status == 'lock-held' else status,
           'launches': []}
    container.cluster.write_json(root / 'state.json', old)
    before = (root / 'state.json').read_bytes()

    def forbidden_spawn(*args, **kwargs):
        raise AssertionError('unfinished staging ownership was replaced')

    monkeypatch.setattr(container.cluster, '_spawn', forbidden_spawn)
    lock = container.cluster._lock(root) if status == 'lock-held' else contextlib.nullcontext()
    with lock:
        with pytest.raises(container.cluster.ClusterError, match='DEPLOYMENT_BUSY|SIF_STAGE_PREVIOUS_UNCLOSED'):
            container.stage_image(config, args, evidence, actor['credential_home'],
                                  actor['id'], config['nodes'][0]['nfd']['socket'])
    assert (root / 'state.json').read_bytes() == before


@pytest.mark.parametrize('mutation, expected', [
    ('config', 'CONFIGURATION_MISMATCH'), ('release', 'RELEASE_MANIFEST_MISMATCH'),
    ('mode', 'FROZEN_FILE_NOT_PRIVATE'), ('boot', 'FROZEN_BINDING_INVALID'),
])
def test_node_frozen_input_requires_all_operation_bindings(node_container, mutation, expected):
    config, container, frozen, _, run = node_container
    assert run('--actor', 'p0').returncode == 0
    digest = hashlib.sha256(json.dumps(config, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
    release = hashlib.sha256(Path(config['release']['manifest']).read_bytes()).hexdigest()
    boot = 'b' * 32
    if mutation == 'config':
        changed = copy.deepcopy(config)
        changed['deployment_id'] = 'changed'
        frozen.write_text(json.dumps(changed))
    elif mutation == 'release':
        release = '0' * 64
    elif mutation == 'mode':
        frozen.chmod(0o644)
    else:
        boot = 'not-an-operation-boot'
    with pytest.raises(container.cluster.ClusterError, match=expected):
        container.load_frozen(frozen, digest, boot, release)


@pytest.mark.parametrize('visibility', ['', '2,2', '2,3', '-1', 'GPU-a,,GPU-b'])
def test_normalized_wrapper_rejects_bad_step_gpu_before_staging(node_container, visibility):
    config, _, frozen, capture, run = node_container
    next(actor for actor in config['actors'] if actor['id'] == 'p0')['resources']['gpu_devices'] = ['0']
    config['nodes'][0]['gpu_devices'] = ['0']
    result = run('--actor', 'p0', environment={'CUDA_VISIBLE_DEVICES': visibility})
    assert result.returncode != 0
    assert 'CONTAINER_STEP_GPU_VISIBILITY_INVALID' in result.stderr
    assert not capture.exists()
    assert not (frozen.parent.parent / 'image-cache').exists()


@pytest.mark.parametrize('mutation, expected', [
    ('record', 'DIGEST_MISMATCH'), ('image', 'SIF_DIGEST_MISMATCH'),
    ('node', 'ALLOCATION_NODE_MISMATCH'), ('home', 'aliased-home'),
    ('ancestor', 'untrusted ancestor'),
    ('output', 'FOREIGN_CREDENTIAL_EXPOSURE'), ('overlay', 'RUNTIME_OVERLAY_FORBIDDEN'),
])
def test_normalized_wrapper_rejects_incorrect_node_inputs(node_container, mutation, expected):
    config, _, frozen, capture, run = node_container
    actor_id = 'p0'
    if mutation == 'record':
        path = Path(config['platform']['build_record'])
        record = json.loads(path.read_text())
        record['hostRole'] = 'host-build'
        path.write_text(json.dumps(record))
    elif mutation == 'image':
        path = Path(config['platform']['sif'])
        path.write_bytes(b'x' * path.stat().st_size)
    elif mutation == 'node':
        config['nodes'][0]['host'] = 'wrong-allocation-node'
    elif mutation == 'home':
        actor = next(actor for actor in config['actors'] if actor['id'] == actor_id)
        link = frozen.parent.parent / 'aliased-home'
        link.symlink_to(actor['credential_home'])
        actor['credential_home'] = str(link)
    elif mutation == 'ancestor':
        Path(config['actors'][0]['credential_home']).parent.chmod(0o775)
    elif mutation == 'output':
        actor_id = 'requester'
        config['requester']['turns'][0]['output_file'] = str(
            Path(config['actors'][0]['credential_home']).parent / 'output.json')
    else:
        config['model']['plan'] = config['release']['prefix'] + '/runtime-file'
    result = run('--actor', actor_id)
    assert result.returncode != 0
    assert expected in result.stderr
    assert not capture.exists()


@pytest.mark.parametrize('management', ['nfd', 'nfdc'])
def test_normalized_management_uses_separate_home_and_socket_mount(node_container, management):
    config, _, _, capture, run = node_container
    result = run('--management', management, '--node', 'local')
    assert result.returncode == 0, result.stderr
    item = json.loads(capture.read_text())
    argv = item['argv']
    binds = [argv[index + 1] for index, word in enumerate(argv) if word == '--bind']
    for actor in config['actors']:
        assert not any(actor['credential_home'] in bind for bind in binds)
    endpoint = config['nodes'][0]['nfd']['socket']
    target = str(Path(endpoint).parent) if management == 'nfd' else endpoint
    mode = 'rw' if management == 'nfd' else 'ro'
    assert target + ':' + target + ':' + mode in binds
    assert '--nv' not in argv


def test_normalized_wrapper_cannot_start_an_external_forwarder(node_container):
    config, _, _, capture, run = node_container
    config['nodes'][0]['nfd']['mode'] = 'external'
    result = run('--management', 'nfd', '--node', 'local')
    assert result.returncode != 0
    assert 'CONTAINER_EXTERNAL_NFD_NOT_OWNED' in result.stderr
    assert not capture.exists()


@pytest.mark.parametrize('timing', (False, True))
def test_wrapper_default_keeps_role_owner_on_host(node_container, timing, monkeypatch):
    config, container, frozen, capture, _ = node_container
    owner = importlib.import_module('_spec217_ops.node')
    calls = []
    def run_role(args):
        calls.append(args)
        return dict(status='STOPPED', execution='COMPLETE')
    monkeypatch.setattr(owner, 'run_role', run_role)
    frozen.parent.mkdir(mode=0o700, exist_ok=True)
    container.cluster.write_json(frozen, config)
    args = _role_args(config, frozen, actor='p0')
    args.command = []
    args.timing = timing
    container.execute(args)
    assert len(calls) == 1 and calls[0].host_container is True
    assert calls[0].timing is timing
    assert not capture.exists()


def _role_args(config, frozen, actor='requester', management=None, timeout=1):
    return SimpleNamespace(deployment=frozen, boot_id='b' * 32,
        configuration_sha256=hashlib.sha256(
            json.dumps(config, sort_keys=True, separators=(',', ':')).encode()).hexdigest(),
        release_sha256=hashlib.sha256(Path(config['release']['manifest']).read_bytes()).hexdigest(),
        actor=actor, management=management, node='local' if management else None,
        timeout=timeout, debug=False)


def test_host_container_commands_keep_native_helpers_in_owned_groups(ops):
    owner = importlib.import_module('_spec217_ops.node')
    args = SimpleNamespace(deployment=Path('/owned/configuration.json'), boot_id='b' * 32,
        configuration_sha256='a' * 64, release_sha256='c' * 64, timeout=30,
        actor='provider', management=None, node=None, debug=False, timing=False)
    native = ['/opt/di/bin/di-native-provider', '--serve']
    actor = owner._container_command(args, native)
    helper = owner._container_command(args, native, separate_session=False)
    assert actor[actor.index('--') + 1:] == ['/usr/bin/setsid', *native]
    assert helper[helper.index('--') + 1:] == native
    assert '_node' not in actor and 'ndnsf-di' not in actor


def test_native_steps_explicitly_export_bindings_from_isolated_batch(ops):
    allocation = importlib.import_module('_spec217_ops.allocation')
    config = dict(nodes=[dict(id='node', host='fixture-host', cpus=1, nfd=dict(mode='managed'))])
    for kind in ('nfd', 'nfdc', 'requester', 'controller', 'provider', 'audit', 'gpu-probe'):
        role = dict(id=kind, kind=kind, node='node', resources=dict(cpus=1, gpu_devices=[]))
        command = allocation.step_arguments(config, role)
        assert command.count('--export=ALL') == 1
        assert '--gres=none' in command
        binding = '--cpu-bind=none' if kind in ('audit', 'gpu-probe') else '--cpu-bind=threads'
        assert [arg for arg in command if arg.startswith('--cpu-bind=')] == [binding]


@pytest.mark.parametrize('debug', [False, True])
def test_host_gpu_owner_keeps_step_pool_mask_until_container_scopes_actor(node_container,
                                                                       monkeypatch, debug):
    config, container, frozen, _, _ = node_container
    owner = importlib.import_module('_spec217_ops.node')
    actor = next(item for item in config['actors'] if item['id'] == 'p0')
    actor['resources']['gpu_devices'] = ['3']
    config['nodes'][0]['gpu_devices'] = ['3', '1']
    config['platform']['slurm']['gpu']['count'] = 2
    container.cluster.write_json(frozen, config)
    args = _role_args(config, frozen, actor='p0', timeout=3)
    args.host_container = True
    args.debug = debug
    log_filter = '*=NONE:ndnsf.di.RuntimeEvidence=WARN'
    monkeypatch.setenv('NDNSF_DI_DIAGNOSTIC_LOG_FILTER', log_filter)
    _role_environment(monkeypatch, args, 'step.p0')
    monkeypatch.setenv('CUDA_VISIBLE_DEVICES', '0,1')
    monkeypatch.setenv('SLURM_STEP_GPUS', '2,6')
    pool_event = _gpu_event(config, args, container.management_role_id('gpu-probe', 'local'))
    pool = container.read_gpu_probe(json.dumps(pool_event), args, config['nodes'][0],
                                   pool_event['role_id'], 2)
    container.cluster.write_json(frozen.parent/'nodes/local/gpu-allocation.json', pool)
    def inspect(args, config, kinds, state, root, env, guard):
        assert env['CUDA_VISIBLE_DEVICES'] == '0,1'
    monkeypatch.setattr(owner, '_inspect_container_install', inspect)
    monkeypatch.setattr(owner, '_identity', lambda *a, **kw: None)
    def finite(state, root, argv, env, guard, **kwargs):
        assert env['CUDA_VISIBLE_DEVICES'] == '0,1'
        tag = 'management-0'
        bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID=tag,
            NDNSF_DEPLOYMENT_BOOT_ID=args.boot_id,
            NDNSF_DEPLOYMENT_CONFIG_SHA256=args.configuration_sha256)
        state['launches'].append(dict(id=tag, kind='management', bindings=bindings,
            expected_exe='/not-started', spawn_failed=True, native_argv=argv, exit_code=0))
        return json.dumps(_gpu_event(config, args, 'p0', ['GPU-3333-abcd'], 'GPU-3333-abcd'))
    monkeypatch.setattr(owner, '_finite', finite)
    original = container.cluster._native_launch
    def launch(current, actor, root, state, **kwargs):
        _, env = original(current, actor, root, state, **kwargs)
        assert env['CUDA_VISIBLE_DEVICES'] == '0,1'
        event = dict(event='NDNSF_DEPLOYMENT_READY', actor_id=actor['id'],
            identity=actor['identity'], boot_id=args.boot_id,
            config_sha256=args.configuration_sha256, native_boot_id='native')
        code = ('import json,os,signal,time; '
                'assert os.getenv("NDNSF_DI_DIAGNOSTIC_LOG_FILTER") == '
                + repr(log_filter if debug else None) + '; e=' + repr(event) +
                '; e["pid"]=os.getpid(); print(json.dumps(e),flush=True); '
                'time.sleep(.2); os.kill(os.getppid(),signal.SIGTERM); time.sleep(60)')
        return [sys.executable, '-c', code], env
    monkeypatch.setattr(container.cluster, '_native_launch', launch)
    monkeypatch.setattr(owner, '_container_command', lambda args, argv: argv)
    def capture(child, executable, bindings):
        proof = container.cluster.process_identity(child.pid)
        if proof and proof.get('exe') == executable and proof.get('bindings') == bindings:
            return proof, proof['pid'], os.readlink('/proc/self/ns/pid')
        return None
    monkeypatch.setattr(owner, '_native_container_process', capture)
    result = owner.run_role(args)
    assert result['execution'] == 'SERVICE_STOPPED' and result['failure'] is None
    assert result['gpu_visibility'] == 'GPU-3333-abcd'
    assert result['logical_devices'] == ['cuda:0']
    assert result['gpu_admission']['query_launch_id'] == 'management-0'


def test_host_finite_keeps_native_arguments_separate_from_launcher(ops, tmp_path, monkeypatch):
    owner = importlib.import_module('_spec217_ops.node')
    state = dict(boot_id='b'*32, configuration_sha256='a'*64,
                 evidence_root=str(tmp_path), launches=[])
    native = ['/opt/di/libexec/ndnsf-di/ndnsf-di-device-query', '--count', '1']
    launcher = [sys.executable, '-c', 'import sys,time; print("{}",flush=True); '
                'print("INFO: cleanup",file=sys.stderr,flush=True); time.sleep(0.05)']
    monkeypatch.setattr(owner, '_container_command',
        lambda args, argv, separate_session: launcher)
    env = owner.cluster._environment(tmp_path/'home', tmp_path/'nfd.sock', 'provider', state)
    output = owner._finite(state, tmp_path, native, env, lambda: None,
                            container_args=SimpleNamespace())
    assert output.strip() == '{}'
    row = state['launches'][0]
    assert row['native_argv'] == native and row['argv'] == launcher
    assert row['id'] == 'management-0' and row['exit_code'] == 0
    assert Path(row['stderr_log']).read_text() == 'INFO: cleanup\n'


def test_native_ready_and_withdrawal_use_namespace_pid(ops, tmp_path):
    cluster = importlib.import_module('_spec217_ops.cluster')
    actor = dict(id='provider', kind='provider', identity='/test/provider')
    state = dict(boot_id='b' * 32, configuration_sha256='a' * 64)
    log = tmp_path / 'ready.log'
    row = dict(id=actor['id'], kind='provider', log=str(log), proof=dict(pid=12345),
        namespace_proof=dict(pid=7), bindings=dict(NDNSF_DEPLOYMENT_ACTOR_ID='provider',
            NDNSF_DEPLOYMENT_BOOT_ID=state['boot_id'],
            NDNSF_DEPLOYMENT_CONFIG_SHA256=state['configuration_sha256']))
    event = dict(event='NDNSF_DEPLOYMENT_READY', actor_id='provider',
        identity=actor['identity'], boot_id=state['boot_id'],
        config_sha256=state['configuration_sha256'], native_boot_id='native', pid=7)
    log.write_text(json.dumps(event) + '\n')
    assert cluster._ready(row, actor, state)
    withdrawal = dict(event, event='NDNSF_DEPLOYMENT_WITHDRAWN', withdrawal_id='withdraw-1')
    assert cluster._withdrawal_matches(row, withdrawal)
    event['pid'] = row['proof']['pid']
    log.write_text(json.dumps(event) + '\n')
    assert not cluster._ready(row, actor, state)
    withdrawal['pid'] = row['proof']['pid']
    assert not cluster._withdrawal_matches(row, withdrawal)


def test_installed_identity_gate_reads_image_root_and_rejects_modified_bytes(ops, tmp_path):
    parser, _ = ops
    image = tmp_path / 'image'
    prefix = Path('/opt/ndnsf-image')
    ledger = dict(files={})
    programs = ['bin/DI_NativeRequester', 'bin/ndnsf-identity-check',
                'libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker']
    for relative in programs + ['lib/libndn-service-framework.so',
                                'lib/libndnsf-distributed-inference.so']:
        identity = prefix / relative
        actual = image / identity.relative_to('/')
        actual.parent.mkdir(parents=True, exist_ok=True)
        actual.write_bytes(relative.encode())
        mode = 0o755 if relative in programs else 0o644
        actual.chmod(mode)
        ledger['files'][str(identity)] = dict(installed=dict(kind='file', mode=mode,
            sha256=hashlib.sha256(actual.read_bytes()).hexdigest()))
    by_kind = {kind: [] for kind in ('controller', 'artifact-authority', 'requester', 'provider', 'repo')}
    by_kind['requester'] = [dict(external=False)]
    kwargs = dict(image_root=image, extra_programs=(programs[-1],))
    parser._check_installed_files(dict(prefix=str(prefix)), ledger, by_kind, **kwargs)
    holder = image / (prefix / programs[-1]).relative_to('/')
    holder.write_bytes(b'modified holder')
    with pytest.raises(parser.DeploymentConfigError, match='identity/mode mismatch'):
        parser._check_installed_files(dict(prefix=str(prefix)), ledger, by_kind, **kwargs)


@pytest.mark.parametrize('mismatch', [None, 'uid', 'group', 'binding', 'ancestor', 'step'])
def test_native_capture_requires_descendant_job_step_and_role(ops, tmp_path, monkeypatch, mismatch):
    owner = importlib.import_module('_spec217_ops.node')
    proc = tmp_path / 'proc'
    entry = proc / '100'
    (entry / 'ns').mkdir(parents=True)
    (entry / 'stat').write_text('100 (native) S ' + ('1' if mismatch == 'ancestor' else '90') + '\n')
    (entry / 'status').write_text('NSpid:\t100\t7\n')
    (entry / 'cgroup').write_text('0::/slurm/job_123/step_' + ('5' if mismatch == 'step' else '4'))
    (entry / 'ns/pid').symlink_to('pid:[42]')
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID='provider', NDNSF_DEPLOYMENT_BOOT_ID='b' * 32,
                    NDNSF_DEPLOYMENT_CONFIG_SHA256='a' * 64)
    proof = dict(pid=100, pgid=100, uid=os.getuid(), start_ticks=123, state='S',
                 exe='/opt/di/provider', bindings=dict(bindings))
    if mismatch == 'uid':
        proof['uid'] += 1
    elif mismatch == 'group':
        proof['pgid'] = 90
    elif mismatch == 'binding':
        proof['bindings']['NDNSF_DEPLOYMENT_BOOT_ID'] = 'foreign'
    monkeypatch.setenv('SLURM_JOB_ID', '123')
    monkeypatch.setenv('SLURM_STEP_ID', '4')
    monkeypatch.setattr(owner, 'Path', lambda value: proc if value == '/proc' else Path(value))
    monkeypatch.setattr(owner.cluster, 'process_identity', lambda pid: proof if pid == 100 else None)
    result = owner._native_container_process(SimpleNamespace(pid=90), '/opt/di/provider', bindings)
    if mismatch is None:
        assert result == (proof, 7, 'pid:[42]')
    else:
        assert result is None


@pytest.mark.parametrize('failure', [None, 'manifest', 'receipt', 'eof'])
def test_image_inspection_keeps_empty_pipe_and_cleans_on_failure(ops, tmp_path, monkeypatch,
                                                               failure):
    owner = importlib.import_module('_spec217_ops.node')
    calls = []
    child = SimpleNamespace(pid=90, stdin=io.BytesIO(), stdout=io.BytesIO(b'error-frame'),
                            returncode=None)
    child.poll = lambda: child.returncode
    def wait(timeout=None):
        if failure == 'eof':
            raise subprocess.TimeoutExpired('holder', timeout)
        child.returncode = 2
        return 2
    child.wait = wait
    proof = dict(pid=100)
    monkeypatch.setattr(owner.subprocess, 'Popen', lambda *a, **kw: child)
    monkeypatch.setattr(owner, '_native_container_process', lambda *a: (proof, 7, 'pid:[42]'))
    def check(*args, **kwargs):
        assert child.stdin is not None and not child.stdin.closed
        assert child.stdin.getvalue() == b''
        assert kwargs['extra_programs'] == ('libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker',)
        calls.append('verify')
        if failure == 'manifest':
            raise ValueError('manifest mismatch')
    monkeypatch.setattr(owner, '_check_installed_files', check)
    monkeypatch.setattr(owner, '_read_json', lambda _: {})
    def write(*args):
        if failure == 'receipt':
            raise OSError('quota exhausted')
    monkeypatch.setattr(owner, 'write_json', write)
    def stop(record):
        calls.append('native-cleanup')
        if child.returncode is None:
            child.returncode = -15
        return dict(status='ZERO', forced=False)
    monkeypatch.setattr(owner.cluster, 'stop_owned', stop)
    def stop_launcher(_):
        calls.append('launcher-cleanup')
        return dict(forced=False, exitCode=child.returncode)
    monkeypatch.setattr(owner, '_stop_container_launcher', stop_launcher)
    args = SimpleNamespace(deployment=tmp_path/'configuration.json', boot_id='b'*32,
        configuration_sha256='a'*64, release_sha256='c'*64, timeout=30,
        actor='requester', management=None, node=None, debug=False)
    state = {}
    env = dict(NDNSF_DEPLOYMENT_ACTOR_ID='requester', NDNSF_DEPLOYMENT_BOOT_ID='b'*32,
               NDNSF_DEPLOYMENT_CONFIG_SHA256='a'*64)
    invoke = lambda: owner._inspect_container_install(args,
        dict(release=dict(prefix='/opt/di', manifest='/owned/manifest.json')), {}, state,
        tmp_path, env, lambda: None)
    if failure is None:
        invoke()
        assert state['image_inspection']['status'] == 'VERIFIED'
        assert state['image_inspection']['exitCode'] == 2
    else:
        with pytest.raises((ValueError, OSError, subprocess.TimeoutExpired)):
            invoke()
        assert state['image_inspection']['status'] == 'FAILED'
    assert calls[-2:] == ['native-cleanup', 'launcher-cleanup']
    assert child.stdout.closed


def test_image_inspection_retains_early_launcher_error_without_waiting_for_eof(
        ops, tmp_path, monkeypatch):
    owner = importlib.import_module('_spec217_ops.node')
    read_fd, write_fd = os.pipe()
    os.write(write_fd, b'container mount failed')
    stream = os.fdopen(read_fd, 'rb')
    child = SimpleNamespace(stdin=io.BytesIO(), stdout=stream, returncode=1,
                            poll=lambda: 1)
    monkeypatch.setattr(owner.subprocess, 'Popen', lambda *a, **kw: child)
    monkeypatch.setattr(owner, '_native_container_process', lambda *a: None)
    monkeypatch.setattr(owner, '_stop_container_launcher',
                        lambda _: dict(forced=False, exitCode=1))
    args = SimpleNamespace(deployment=tmp_path/'configuration.json', boot_id='b'*32,
        configuration_sha256='a'*64, release_sha256='c'*64, timeout=30,
        actor='requester', management=None, node=None, debug=False)
    state = {}
    env = dict(NDNSF_DEPLOYMENT_ACTOR_ID='requester', NDNSF_DEPLOYMENT_BOOT_ID='b'*32,
               NDNSF_DEPLOYMENT_CONFIG_SHA256='a'*64)
    try:
        with pytest.raises(owner.cluster.ClusterError, match='IMAGE_INSPECTION_HOLDER_EXIT:1'):
            owner._inspect_container_install(args,
                dict(release=dict(prefix='/opt/di', manifest='/owned/manifest.json')),
                {}, state, tmp_path, env, lambda: None)
        assert bytes.fromhex(state['image_inspection']['outputHex']) == b'container mount failed'
        assert state['image_inspection']['outputTruncated'] is False
        assert stream.closed
    finally:
        os.close(write_fd)


@pytest.mark.parametrize('interrupted_capture', [False, True])
def test_host_role_drains_native_group_despite_closeout_quota_error(node_container, monkeypatch,
                                                                  interrupted_capture):
    config, container, frozen, _, _ = node_container
    owner = importlib.import_module('_spec217_ops.node')
    args = _role_args(config, frozen, actor='requester', timeout=0.3)
    args.host_container = True
    _role_environment(monkeypatch, args, 'step.requester')
    monkeypatch.setattr(owner, 'load_frozen', lambda *a, **kw: config)
    monkeypatch.setattr(owner, '_identity', lambda *a, **kw: None)
    monkeypatch.setattr(owner, '_inspect_container_install', lambda *a, **kw: None)
    monkeypatch.setattr(owner, '_container_command', lambda args, argv: argv)
    children = []
    def launch(current, actor, root, state, **kwargs):
        env = container.cluster._environment(actor['credential_home'],
            current['nodes'][0]['nfd']['socket'], actor['id'], state)
        return [sys.executable, '-c', 'import time; time.sleep(60)'], env
    monkeypatch.setattr(container.cluster, '_native_launch', launch)
    def capture(child, executable, bindings):
        proof = container.cluster.process_identity(child.pid)
        if proof and proof.get('exe') == executable and proof.get('bindings') == bindings:
            children.append(proof)
            if interrupted_capture:
                return None
            return proof, proof['pid'], os.readlink('/proc/self/ns/pid')
        return None
    monkeypatch.setattr(owner, '_native_container_process', capture)
    def close(*args):
        raise OSError('EDQUOT injected at closeout write')
    monkeypatch.setattr(container.cluster, '_close', close)
    with pytest.raises(OSError, match='EDQUOT injected'):
        owner.run_role(args)
    assert children
    assert all(container.cluster.owned_state(proof) == 'EXITED' for proof in children)


@pytest.mark.parametrize('timing', (False, True))
def test_allocation_preserves_explicit_timing_mode(node_container, timing):
    config, _, frozen, _, _ = node_container
    allocation = importlib.import_module('_spec217_ops.allocation')
    args = _role_args(config, frozen)
    args.timing = timing
    assert ('--timing' in allocation._bound_arguments(args, 1)) is timing


def _role_environment(monkeypatch, args, role_id):
    for key, value in {'NDNSF_DEPLOYMENT_ACTOR_ID': role_id,
                       'NDNSF_DEPLOYMENT_BOOT_ID': args.boot_id,
                       'NDNSF_DEPLOYMENT_CONFIG_SHA256': args.configuration_sha256,
                       'SLURM_JOB_ID': '12345', 'SLURM_STEP_ID': '3'}.items():
        monkeypatch.setenv(key, value)


@pytest.mark.parametrize('cuda', [False, True])
@pytest.mark.parametrize('io_available', [True, False])
def test_gguf_process_samples_exclude_unowned_pid(ops, tmp_path, monkeypatch, cuda, io_available):
    node = importlib.import_module('_spec217_ops.node')
    processes = importlib.import_module('_spec217_ops.processes')
    env = dict(os.environ, NDNSF_DEPLOYMENT_ACTOR_ID='stage0',
               NDNSF_DEPLOYMENT_BOOT_ID='sampling-test', NDNSF_DEPLOYMENT_CONFIG_SHA256='1' * 64)
    with subprocess.Popen(['/bin/sleep', '30'], env=env, start_new_session=True) as child:
        try:
            proof = processes.process_identity(child.pid)
            io_path = Path('/proc') / str(child.pid) / 'io'
            real_read_text = Path.read_text

            def read_text(path, *args, **kwargs):
                if path != io_path:
                    return real_read_text(path, *args, **kwargs)
                if not io_available:
                    raise FileNotFoundError(path)
                return 'read_bytes: 4096\n'

            monkeypatch.setattr(Path, 'read_text', read_text)
            path = tmp_path / 'provider.jsonl'
            series = dict(file=str(path), count=0, error=None)
            if cuda:
                series.update(gpuUuids=['GPU-a'], gpuError=None)
                rows = f'GPU-a, {child.pid}, 252\nGPU-a, 1, 160\nGPU-b, {child.pid}, 640\n'
                monkeypatch.setattr(node.subprocess, 'check_output', lambda *args, **kw: rows)
            state = {'gguf_process_samples': series}
            node._append_gguf_process_sample(state, proof)
            node._append_gguf_process_sample(state, proof)
            first, second = [json.loads(line) for line in path.read_text().splitlines()]
            assert series['count'] == 2 and series['error'] is None
            boot_id = Path('/proc/sys/kernel/random/boot_id').read_text().strip()
            assert series['clockDomain'].startswith(f'linux-monotonic:{boot_id}:')
            assert 0 < first['steadyNs'] < second['steadyNs']
            assert first['readBytes'] == second['readBytes'] == (4096 if io_available else None)
            assert 0 < first['peakRssBytes'] <= second['peakRssBytes']
            if cuda:
                assert first['gpuMemoryBytes'] == second['gpuMemoryBytes'] == {'GPU-a': 252 << 20}
                assert first['steadyNs'] <= first['gpuSteadyNs'] <= second['steadyNs']
            else:
                assert 'gpuMemoryBytes' not in first

            node._append_gguf_process_sample(state, dict(proof, start_ticks=proof['start_ticks'] + 1))
            assert series['count'] == 2
            assert series['error'] == 'Provider process ownership could not be verified'
        finally:
            child.terminate()
            child.wait(timeout=5)


def test_gguf_slurm_memory_uses_tightest_ancestor(ops, monkeypatch):
    node = importlib.import_module('_spec217_ops.node')
    monkeypatch.setenv('SLURM_JOB_ID', '123')
    monkeypatch.setenv('SLURM_MEM_PER_NODE', '65536')
    job = '/sys/fs/cgroup/system.slice/slurmstepd.scope/job_123'
    group = '/system.slice/slurmstepd.scope/job_123/step_4/user/task_0'
    values = {'/proc/self/cgroup': '0::' + group, job + '/memory.max': str(64 << 30),
              job + '/step_4/user/memory.max': str(48 << 30),
              '/sys/fs/cgroup' + group + '/memory.max': 'max'}
    monkeypatch.setattr(Path, 'is_file', lambda path: str(path) in values)
    monkeypatch.setattr(Path, 'read_text', lambda path: values[str(path)])
    assert node._gguf_slurm_memory() == dict(slurmAllocatedBytes=64 << 30,
                                             cgroupLimitBytes=48 << 30, cgroup=group)
    monkeypatch.setenv('SLURM_JOB_ID', '124')
    with pytest.raises(node.cluster.ClusterError, match='CONTAINER_GGUF_MEMORY_BINDING'):
        node._gguf_slurm_memory()


@pytest.mark.parametrize('mode', ['verified', 'mismatched-reopen', 'copy-failed', 'cancelled',
                                 'already-owned'])
def test_container_provider_stages_verifies_and_releases_gguf(node_container, monkeypatch, mode):
    config, container, frozen, _, _ = node_container
    node = importlib.import_module('_spec217_ops.node')
    parent = frozen.parent.parent
    index, _, _, roles = configure_gguf_paths(config, parent)
    config['requester']['limits'] = dict(max_source_bytes=1 << 20)
    source = parent / 'weights'
    source.mkdir()
    config['platform']['gguf_shard_source'] = str(source)
    owner = Path(config['storage']['scratch_root']) / config['deployment_id'] / 'gguf-material/p0'
    dest = owner / 'Stage0'
    fields = roles[0]['metadata']
    fields.update(ggufShardDirectory=str(dest), ggufMaterialIndexDigest='sha256:' + '1' * 64,
                  ggufModelManifestDigest='sha256:' + '2' * 64)
    Path(config['model']['manifest']).write_text(json.dumps({'services': [
        {'name': config['network']['service'], 'artifacts': roles}]}))
    mount = dict(source='/dev/nvme0n1[/12345/_tmp]', fsroot='/12345/_tmp', fstype='xfs')
    monkeypatch.setattr(node, 'job_tmp', lambda: mount)
    monkeypatch.setattr(container, 'stage_image', lambda *a, **kw: '/tmp/verified-candidate.sif')
    container.cluster.write_json(frozen, config)
    args = _role_args(config, frozen, actor='p0', timeout=3)
    args.host_container = True
    _role_environment(monkeypatch, args, 'step.p0')
    commands = []
    inspected = []
    expected = dict(schema='ndnsf-di-gguf-pipeline-staging-v1',
                    stagedMaterialVerified=True, roles=[dict(role='Stage0', sourceBytes=128)],
                    materialIndexDigest=fields['ggufMaterialIndexDigest'],
                    modelManifestDigest=fields['ggufModelManifestDigest'])

    def finite(state, root, argv, env, guard, **kwargs):
        guard()
        commands.append(argv)
        assert kwargs['separate_stderr']
        assert env['NDNSF_DEPLOYMENT_BOOT_ID'] == args.boot_id
        assert env['NDNSF_DEPLOYMENT_CONFIG_SHA256'] == args.configuration_sha256
        assert '--nv' not in argv
        assert f'{index}:{index}:ro' in argv
        assert not any(str(actor['credential_home']) in argument
                       for actor in config['actors'] for argument in argv)
        if '--stage-pipeline-material' in argv:
            assert argv[-3:] == ['Stage0', str(source), str(dest)]
            assert f'{source}:{source}:ro' in argv
            assert f'{owner}:{owner}:rw' in argv
            assert set(json.loads(Path(argv[-4]).read_text())) == {'schema', 'catalog', 'limits'}
            if mode == 'copy-failed':
                raise container.cluster.ClusterError('copy failure from the indexer')
            if mode == 'cancelled':
                os.kill(os.getpid(), signal.SIGTERM)
                guard()
            dest.mkdir(mode=0o700)
            return json.dumps(expected)
        assert argv[-2:] == ['Stage0', str(dest)]
        assert f'{owner}:{owner}:ro' in argv
        assert not any(str(source) + ':' in argument for argument in argv)
        return json.dumps(expected if mode != 'mismatched-reopen'
                          else dict(expected, materialIndexDigest='wrong'))

    def inspect(*args):
        inspected.append(dest.is_dir())
        _, _, _, mounts, _ = container.role_mounts(
            config, frozen, next(actor for actor in config['actors'] if actor['id'] == 'p0'))
        assert mounts[dest] == 'ro' and source not in mounts
        raise container.cluster.ClusterError('fixture stops after the staging gate')

    monkeypatch.setattr(node, '_finite', finite)
    monkeypatch.setattr(node, '_inspect_container_install', inspect)
    if mode == 'already-owned':
        dest.mkdir(parents=True, mode=0o700)
    result = node.run_role(args)
    assert result['status'] == 'STOPPED'
    assert result['readiness'] == 'UNVERIFIED'
    if mode == 'verified':
        assert len(commands) == 2 and inspected == [True], result['failure']
        assert result['gguf_staging']['status'] == 'VERIFIED'
        assert result['gguf_staging']['receipts'] == [expected]
    elif mode == 'already-owned':
        assert commands == [] and inspected == []
        assert result['gguf_staging'] is None and dest.is_dir()
    elif mode == 'cancelled':
        assert len(commands) == 1 and inspected == []
        assert result['gguf_staging']['status'] == 'INTERRUPTED'
    else:
        assert len(commands) == (1 if mode == 'copy-failed' else 2) and inspected == [], result['failure']
        assert result['gguf_staging']['status'] == 'FAILED'
    if mode != 'already-owned':
        assert result['gguf_staging']['released'] is True and not owner.exists()


@pytest.mark.parametrize('mode', ['complete', 'wrong-ready', 'service-exit', 'service-stop',
                                 'timeout', 'identity-fail', 'residual-worker', 'cancel-ready',
                                 'cancel-pre-ready', 'cancel-requester', 'stale-cancel',
                                 'malformed-cancel', 'provider-withdrawn', 'withdrawal-wrong-boot',
                                 'cancel-crash', 'withdrawal-local-logs'])
def test_inner_owner_tracks_real_child_readiness_terminal_and_cleanup(node_container, monkeypatch, mode):
    config, container, frozen, _, run = node_container
    node = importlib.import_module('_spec217_ops.node')
    local_log_root = None
    if mode == 'withdrawal-local-logs':
        mode = 'provider-withdrawn'
        local_log_root = frozen.parent.parent / 'local-actor-logs'
        config['storage']['actor_log_root'] = str(local_log_root)
    monkeypatch.setattr(node, '_CANCEL_CHECK_INTERVAL', 0.01)
    cancel_checks = []
    if mode == 'timeout':
        monkeypatch.setattr(node, '_CANCEL_CHECK_INTERVAL', 1.0)
        original_cancelled = container.cluster._cancelled

        def check_cancelled(*args):
            cancel_checks.append(time.monotonic())
            return original_cancelled(*args)

        monkeypatch.setattr(container.cluster, '_cancelled', check_cancelled)
    identity = Path(config['release']['prefix']) / 'bin/ndnsf-identity-check'
    identity.write_text('#!/bin/sh\nexit ' + ('9' if mode == 'identity-fail' else '0') + '\n')
    ledger_path = Path(config['release']['manifest'])
    ledger = json.loads(ledger_path.read_text())
    ledger['files'][str(identity)]['installed']['sha256'] = hashlib.sha256(identity.read_bytes()).hexdigest()
    ledger_path.write_text(json.dumps(ledger))
    actor_id = ('p0' if mode in ('service-exit', 'service-stop', 'wrong-ready', 'cancel-ready',
                               'cancel-pre-ready', 'stale-cancel', 'malformed-cancel',
                               'provider-withdrawn', 'withdrawal-wrong-boot', 'cancel-crash') else 'requester')
    assert run('--actor', actor_id).returncode == 0
    args = _role_args(config, frozen, actor=actor_id, timeout=0.4)
    if local_log_root is not None:
        args.phase_id = 'trace-phase'
    args.timing = mode == 'complete'
    _role_environment(monkeypatch, args, actor_id)
    original = container.cluster._native_launch
    spawned = []

    def launch(current, actor, directory, state, **kwargs):
        _, env = original(current, actor, directory, state, **kwargs)
        assert state['runtime_timing'] is args.timing
        assert env.get('NDNSF_DI_RUNTIME_TIMING') == ('1' if args.timing else None)
        record = {'event': 'NDNSF_DEPLOYMENT_READY', 'identity': actor['identity'],
                  'actor_id': actor['id'], 'boot_id': state['boot_id'],
                  'config_sha256': state['configuration_sha256'], 'native_boot_id': 'controlled-child'}
        if mode == 'wrong-ready':
            record['boot_id'] = 'wrong-boot'
        code = ('import json,os,time; item=' + repr(record) + '; item["pid"]=os.getpid(); '
                'print(json.dumps(item),flush=True); ' +
                ('time.sleep(60)' if mode in ('wrong-ready', 'timeout') else 'time.sleep(0.03)'))
        if actor['kind'] == 'requester':
            code = 'import time; ' + ('time.sleep(60)' if mode == 'timeout' else 'time.sleep(0.03)')
        if mode == 'service-stop':
            code += '; time.sleep(0.1); import signal; os.kill(os.getppid(),signal.SIGTERM); time.sleep(60)'
        if mode in ('provider-withdrawn', 'withdrawal-wrong-boot'):
            code += ('; time.sleep(0.1); item["event"]="NDNSF_DEPLOYMENT_WITHDRAWN"; '
                     'item["withdrawal_id"]="withdraw-123"; ')
            if mode == 'withdrawal-wrong-boot':
                code += 'item["boot_id"]="wrong-boot"; '
            code += 'print(json.dumps(item),flush=True)'
        if mode == 'cancel-crash':
            code += '; import signal; signal.signal(signal.SIGTERM, lambda *_: os._exit(134))'
        if mode in ('cancel-ready', 'cancel-pre-ready', 'cancel-requester', 'stale-cancel',
                    'cancel-crash',
                    'malformed-cancel'):
            marker = (frozen.parent / 'actors' / actor_id / 'runtime' /
                      config['deployment_id'] / 'cancel.json')
            body = ('{' if mode == 'malformed-cancel' else
                    json.dumps({'boot_id': 'old-boot' if mode == 'stale-cancel' else args.boot_id}))
            if mode == 'cancel-pre-ready':
                code = 'import time; time.sleep(0.03)'
            code += ('; time.sleep(0.12); from pathlib import Path; Path(' + repr(str(marker)) +
                     ').write_text(' + repr(body) + '); time.sleep(60)')
        if mode == 'residual-worker':
            code = ('import os,signal,time\nread,write=os.pipe()\npid=os.fork()\n'
                    'if pid == 0:\n os.close(read)\n signal.signal(signal.SIGTERM,signal.SIG_IGN)\n'
                    ' os.write(write,b"R")\n time.sleep(60)\n os._exit(0)\n'
                    'os.close(write)\nos.read(read,1)\ntime.sleep(0.03)\n')
        return [sys.executable, '-c', code], env

    real_spawn = container.cluster._spawn

    def spawn(*argv, **kwargs):
        child, row = real_spawn(*argv, **kwargs)
        spawned.append(child)
        return child, row

    monkeypatch.setattr(container.cluster, '_native_launch', launch)
    monkeypatch.setattr(container.cluster, '_spawn', spawn)
    result = node.run_role(args)
    assert result['status'] == 'STOPPED'
    assert result['runtime_timing'] is args.timing
    assert result['host_audit'] == 'UNKNOWN' and result['cleanup_scope'] == 'PID_NAMESPACE'
    assert result['pid_namespace'] == os.readlink('/proc/self/ns/pid')
    assert result['job_id'] == '12345' and result['step_id'] == '3'
    assert all(item['status'] == 'ZERO' for item in result['cleanup'])
    assert all(container.cluster.owned_state(row['proof']) == 'EXITED' for row in result['launches'])
    if mode == 'complete':
        assert result['readiness'] == 'FINITE_EXITED' and result['execution'] == 'COMPLETE'
        assert result['exit_code'] == 0 and result['failure'] is None
    elif mode == 'provider-withdrawn':
        assert result['readiness'] == 'WITHDRAWN' and result['execution'] == 'SERVICE_STOPPED'
        assert result['exit_code'] == 0 and result['failure'] is None
        assert result['launches'][-1]['withdrawal']['withdrawal_id'] == 'withdraw-123'
    elif mode == 'service-stop':
        assert result['readiness'] == 'NATIVE_READY' and result['execution'] == 'SERVICE_STOPPED'
        assert result['exit_code'] == -signal.SIGTERM and result['failure'] is None
    elif mode == 'cancel-ready':
        assert result['readiness'] == 'NATIVE_READY'
        assert result['execution'] == 'SERVICE_STOPPED' and result['failure'] is None
    elif mode in ('cancel-pre-ready', 'cancel-requester'):
        assert result['execution'] == 'INTERRUPTED'
        assert result['failure'] == 'DEPLOYMENT_CANCELLED'
    elif mode == 'cancel-crash':
        assert result['execution'] == 'FAILED'
        assert result['failure'] == 'NATIVE_ROLE_SHUTDOWN_EXIT:p0:134'
        assert result['exit_code'] == 134
    else:
        assert result['execution'] == 'FAILED' and result['failure']
        if mode == 'wrong-ready':
            assert result['readiness'] == 'UNVERIFIED'
        if mode == 'identity-fail':
            assert len(result['launches']) == 1
        if mode == 'residual-worker':
            assert result['exit_code'] == 0
            assert result['failure'] == 'REQUESTER_GROUP_CLEANUP:ZERO'
            assert next(item for item in result['cleanup'] if item['id'] == actor_id)['forced']
        if mode == 'stale-cancel':
            assert result['failure'].startswith('NATIVE_ROLE_TIMEOUT:')
        if mode == 'malformed-cancel':
            assert result['failure'] != 'DEPLOYMENT_CANCELLED'
        if mode == 'timeout':
            assert len(cancel_checks) == 1
    receipt = frozen.parent / 'actors' / actor_id / 'receipt.json'
    if local_log_root is not None:
        receipt = receipt.parent / 'phases' / args.phase_id / receipt.name
        runtime = receipt.parent / 'runtime' / config['deployment_id']
        log = (local_log_root / config['deployment_id'] / args.boot_id / config['nodes'][0]['id'] /
               actor_id / 'phases' / args.phase_id / (actor_id + '.log'))
        assert json.loads(receipt.read_bytes())['launches'][-1]['log'] == str(log)
        assert not (runtime / log.name).exists()
        assert (runtime / 'state.json').is_file()
        assert log.parent.stat().st_mode & 0o777 == 0o700
        assert [json.loads(line)['event'] for line in log.read_text().splitlines()] == [
            'NDNSF_DEPLOYMENT_READY', 'NDNSF_DEPLOYMENT_WITHDRAWN']
        assert Path(result['launches'][0]['log']).parent == runtime
    before = receipt.read_bytes()
    with pytest.raises(container.cluster.ClusterError, match='NATIVE_ROLE_ALREADY_ENTERED'):
        node.run_role(args)
    assert receipt.read_bytes() == before
    assert all(child.poll() is not None for child in spawned)


@pytest.mark.parametrize('physical', ['5', 'GPU-1234-abcd'])
def test_native_launch_preserves_physical_mask_and_offers_logical_cuda(node_container, physical):
    config, container, frozen, _, _ = node_container
    actor = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    actor['resources']['gpu_devices'] = [physical]
    directory = frozen.parent / 'translation'
    directory.mkdir(mode=0o700)
    argv, env = container.cluster._native_launch(config, actor, directory,
        {'boot_id': 'b' * 32, 'configuration_sha256': 'a' * 64}, visible_devices=physical)
    assert env['CUDA_VISIBLE_DEVICES'] == physical
    assert argv[argv.index('--offer-device') + 1] == 'cuda:0'


@pytest.mark.parametrize('advertised_grace', [None, 20_000])
def test_allocation_roles_receive_their_own_stop_grace(ops, monkeypatch, tmp_path,
                                                       advertised_grace):
    module = importlib.import_module('_spec217_ops.allocation')
    roles = [{'id': name} for name in ('nfd.worker', 'provider-1')]
    state = {'roles': roles}
    now = 0.0
    stop_times = {}

    def sleep(seconds):
        nonlocal now
        now += seconds

    def write_stop(path, value):
        assert value == {'boot_id': 'boot'}
        stop_times[path.parents[2].name] = now

    def poll(role_id):
        started = stop_times.get(role_id)
        duration = 16.0 if advertised_grace and role_id == 'provider-1' else 6.0
        return 0 if started is not None and now - started >= duration else None

    def read_role(args, role, **kwargs):
        launches = []
        if advertised_grace and role['id'] == 'provider-1':
            launches.append(dict(id=role['id'], kind='provider', stop_grace_ms=advertised_grace))
        return dict(status='SERVICES_READY', launches=launches)

    for role in roles:
        role_root = tmp_path / role['id']
        role_root.mkdir(mode=0o700)
        (role_root / 'runtime').mkdir(mode=0o700)
        (role_root / 'runtime' / 'run').mkdir(mode=0o700)
    children = {role['id']: SimpleNamespace(poll=lambda role_id=role['id']: poll(role_id))
                for role in roles}
    monkeypatch.setattr(module, 'time', SimpleNamespace(monotonic=lambda: now, sleep=sleep))
    monkeypatch.setattr(module, 'write_json', write_stop)
    monkeypatch.setattr(module, 'read_role', read_role)
    monkeypatch.setattr(module, '_receipt_path',
                        lambda args, role, **kwargs: tmp_path / role['id'] / 'receipt.json')

    assert module._stop_role_owners({'deployment_id': 'run'}, SimpleNamespace(boot_id='boot'),
                                    state, children) == []
    assert state['role_stop_requests'] == [
        {'role_id': 'provider-1', 'status': 'EXITED'},
        {'role_id': 'nfd.worker', 'status': 'EXITED'},
    ]
    assert now > module._ROLE_STOP_GRACE_SECONDS
    if advertised_grace:
        assert stop_times['nfd.worker'] - stop_times['provider-1'] >= 16.0


@pytest.fixture
def allocation_facility(node_container, monkeypatch):
    """Replace only external Slurm/SIF facilities with real owned POSIX children."""
    config, container, frozen, _, run = node_container
    assert run('--actor', 'p0').returncode == 0
    module = importlib.import_module('_spec217_ops.allocation')
    args = _role_args(config, frozen, actor=None, timeout=6)
    args.routes_only = False
    args.audit_node = args.observe_role = None
    args.evidence = frozen.parent
    monkeypatch.setenv('SLURM_JOB_ID', '12345')
    monkeypatch.setenv('SLURM_JOB_NODELIST', config['nodes'][0]['host'])
    installed_root = Path(container.__file__).parents[2]
    python = str(installed_root.parents[2] / 'bin/python3')
    monkeypatch.setattr(module, 'sys', SimpleNamespace(executable=python))
    events = frozen.parent / 'facility-events.jsonl'
    helper = frozen.parent / 'facility.py'
    helper.write_text('''import json,os,signal,socket,sys,time
from pathlib import Path
os.umask(0o077)
payload=json.loads(sys.argv[1]); root=Path(payload['root']); mode=payload['mode']
role=payload.get('role'); kind=payload.get('kind'); node=payload.get('node')
def write(path,value):
 path.parent.mkdir(parents=True,exist_ok=True,mode=0o700)
 temporary=path.with_suffix('.tmp'); temporary.write_text(json.dumps(value)); temporary.chmod(0o600)
 temporary.replace(path)
def event(value):
 fd=os.open(root/'facility-events.jsonl',os.O_CREAT|os.O_WRONLY|os.O_APPEND,0o600)
 os.write(fd,(json.dumps(value)+'\\n').encode()); os.close(fd)
base=payload['binding']
if payload['facility']=='hosts':
 print(payload['host'],flush=True); time.sleep(0.03); sys.exit(0)
if payload['facility']=='gpu':
 value=dict(base,schema='ndnsf-di-gpu-probe-v1',event='NDNSF_DI_GPU_PROBE',role_id=payload['probe_role'],
            step_id='3',step_gpus='2,6',device_order='PCI_BUS_ID',host=socket.gethostname(),visibility='0,1',
            visible_uuids=['GPU-3333-abcd','GPU-5555-abcd'],
            inventory=[dict(physical_id='5',uuid='GPU-5555-abcd'),dict(physical_id='3',uuid='GPU-3333-abcd')])
 if mode=='gpu-wrong-binding': value['boot_id']='wrong-boot'
 print(json.dumps(value),flush=True); event(['gpu',node]); time.sleep(0.03); sys.exit(0)
if payload['facility']=='audit':
 suffix=role or 'final'
 value=dict(base,schema='ndnsf-di-host-node-audit-v1',node_id=node,
            host=socket.gethostname(),processes=[],errors=[],
            status='UNKNOWN' if mode=='audit-fail' else ('OBSERVED' if role else 'ZERO'))
 if role and role.startswith('nfd.') and mode!='missing-cs':
  value['cs']=dict(capacity=0,nEntries=1 if mode=='nonzero-cs' else 0)
 if role:
  receipt=json.loads(Path(payload['native_receipt']).read_text())
  proof=dict(receipt['launches'][0]['proof'],nspid=[receipt['launches'][0]['proof']['pid']],
             pid_namespace=receipt['pid_namespace'],cgroup='0::/slurm/job_12345/step_3')
  value.update(role_id=role,native_process=proof)
 if payload.get('phase') in ('forwarding-before','forwarding-after'):
  suffix=payload['phase']
  if mode!='missing-forwarding':
   value['forwarding']=dict(report='<nfdStatus/>',observed_ns=time.monotonic_ns(),
                            socket=payload['socket'],interface={'scope':'host'})
  write(root/'nodes'/node/(suffix+'.json'),value)
 else:
  write(root/'nodes'/node/('host-audit-'+suffix+'.json'),value)
 event(['audit',suffix]); time.sleep(0.03); sys.exit(0 if value['status']!='UNKNOWN' else 1)
if payload['facility']=='routes':
 value=dict(base,schema='ndnsf-di-host-operation-v1',status='STOPPED',execution='COMPLETE',
            roles=payload['roles'])
 for item in payload['roles']:
  receipt=dict(base,schema='ndnsf-di-node-role-v1',role_id=item['id'],role_kind='nfdc',
               node_id=item['node'],step_id='3',cleanup_scope='PID_NAMESPACE',readiness='MANAGEMENT_VERIFIED',
               status='STOPPED',execution='COMPLETE',failure=None,cleanup=[],exit_code=0)
  write(root/'nodes'/item['node']/'nfdc'/'receipt.json',receipt)
 write(root/'routes.json',value); event(['routes']); time.sleep(0.03); sys.exit(0)
if mode=='pre-entry-fail' and kind=='controller':
 event(['pre-entry-fail',role]); time.sleep(0.03); sys.exit(8)
path=(root/'nodes'/node/kind/'receipt.json' if kind in ('nfd','nfdc') else root/'actors'/role/'receipt.json')
value=dict(base,schema='ndnsf-di-node-role-v1',role_id=role,role_kind=kind,node_id=node,
           cleanup_scope='PID_NAMESPACE',status='SERVICES_READY',execution='RUNNING',failure=None,
           readiness='SOCKET_BOUND' if kind=='nfd' else 'NATIVE_READY',cleanup=[],exit_code=None)
proof=dict(pid=os.getpid(),uid=os.getuid(),start_ticks=int(Path('/proc/self/stat').read_text().rsplit(')',1)[1].split()[19]),
           exe=os.readlink('/proc/self/exe'),bindings={'NDNSF_DEPLOYMENT_ACTOR_ID':role,
             'NDNSF_DEPLOYMENT_BOOT_ID':base['boot_id'],
             'NDNSF_DEPLOYMENT_CONFIG_SHA256':base['configuration_sha256']})
value.update(step_id='3',pid_namespace=os.readlink('/proc/self/ns/pid'),launches=[dict(id=role,proof=proof)])
if kind=='requester': value.update(status='REQUEST_RUNNING',readiness='FINITE_RUNNING')
if mode=='pre-ready-cancel' and kind=='controller':
 value.update(status='STARTING',execution='STARTING',readiness='UNVERIFIED')
if mode=='wrong-ready' and kind=='controller': value['boot_id']='wrong-boot'
if mode=='service-fail' and kind=='controller':
 value.update(status='STOPPED',execution='FAILED',failure='controlled native service failure')
 write(path,value); event(['role',role]); time.sleep(0.03); sys.exit(9)
def stop(signum,frame):
 value.update(status='STOPPED',execution='INTERRUPTED' if kind=='requester' else 'SERVICE_STOPPED',
              exit_code=-signum)
 if mode=='shutdown-crash' and kind=='provider':
  value.update(execution='FAILED',failure='NATIVE_ROLE_SHUTDOWN_EXIT:'+role+':134',exit_code=134)
 write(path,value); event(['stopped',role]); sys.exit(0)
signal.signal(signal.SIGTERM,stop)
runtime=path.parent/'runtime'/payload['deployment_id']
runtime.mkdir(parents=True,exist_ok=True,mode=0o700)
cached_missing=mode=='negative-cache' and not (runtime/'cancel.json').exists()
write(path,value); event(['role',role])
if mode=='service-degraded' and kind=='controller':
 time.sleep(0.08); value.update(execution='FAILED',failure='native child failed during drain'); write(path,value)
if kind=='nfdc':
 value.update(status='STOPPED',execution='COMPLETE',readiness='MANAGEMENT_VERIFIED',exit_code=0)
 write(path,value); time.sleep(0.03); sys.exit(0)
if kind=='requester' and mode=='signal': os.kill(os.getppid(),signal.SIGTERM)
if kind=='requester' and mode not in ('timeout','signal'):
 time.sleep(0.25)
 code=7 if mode=='requester-fail' else 0
 value.update(status='STOPPED',execution='FAILED' if code else 'COMPLETE',exit_code=code)
 write(path,value); sys.exit(code)
while True:
 marker=runtime/'cancel.json'
 if mode!='ignore-cancel' and not cached_missing and marker.exists() and json.loads(marker.read_text()).get('boot_id')==base['boot_id']:
  stop(signal.SIGTERM,None)
 time.sleep(0.05)
''')
    real_spawn = container.cluster._spawn
    children = []
    scenario = {'mode': 'complete'}

    def spawn(state, root, tag, kind, command, env, guard):
        payload = dict(root=str(frozen.parent), mode=scenario['mode'],
                       deployment_id=config['deployment_id'], binding={
            'boot_id': args.boot_id, 'configuration_sha256': args.configuration_sha256,
            'release_sha256': args.release_sha256, 'job_id': '12345'})
        if command[0].endswith('scontrol'):
            payload.update(facility='hosts', host=config['nodes'][0]['host'])
        elif '--routes-only' in command:
            payload.update(facility='routes', roles=[role for role in module._roles(config)
                                                     if role['kind'] == 'nfdc'])
        elif '--audit-node' in command:
            payload.update(facility='audit', node=command[command.index('--audit-node') + 1],
                           role=command[command.index('--observe-role') + 1]
                                if '--observe-role' in command else None)
            if payload['role']:
                native = next(role for role in module._roles(config) if role['id'] == payload['role'])
                payload['native_receipt'] = str(module._receipt_path(args, native))
                if '--phase-id' in command:
                    payload.update(phase=command[command.index('--phase-id') + 1],
                                   socket=config['nodes'][0]['nfd']['socket'])
        elif '--management' in command and command[command.index('--management') + 1] == 'gpu-probe':
            payload.update(facility='gpu', node=command[command.index('--node') + 1], probe_role=tag)
        else:
            if '--actor' in command:
                role = next(role for role in config['actors']
                            if role['id'] == command[command.index('--actor') + 1])
            else:
                node_id = command[command.index('--node') + 1]
                role_kind = command[command.index('--management') + 1]
                role = dict(id=container.management_role_id(role_kind, node_id),
                            node=node_id, kind=role_kind)
            payload.update(facility='role', role=role['id'], node=role['node'], kind=role['kind'])
        child, row = real_spawn(state, root, tag, kind,
                               [sys.executable, str(helper), json.dumps(payload)], env, guard)
        children.append(child)
        child.allocation_argv = list(command)
        return child, row

    monkeypatch.setattr(container.cluster, '_spawn', spawn)
    # External facilities are substituted after argv construction. The actual
    # production process ownership, waiting, receipts and teardown remain active.
    monkeypatch.setattr(module, '_executable', lambda command: [
        '/usr/bin/' + command[0] if command[0] in ('srun', 'scontrol') else command[0], *command[1:]])
    try:
        yield config, module, args, scenario, events, children
    finally:
        for child in children:
            if child.poll() is None:
                os.killpg(child.pid, signal.SIGKILL)
                child.wait(timeout=5)


@pytest.mark.parametrize('mode', ['complete', 'wrong-ready', 'service-fail', 'service-degraded',
                                 'requester-fail', 'audit-fail', 'timeout', 'signal', 'pre-entry-fail',
                                 'ignore-cancel', 'pre-ready-cancel', 'negative-cache', 'shutdown-crash',
                                 'missing-cs', 'nonzero-cs'])
def test_allocation_owner_orders_real_steps_and_keeps_failure_boundaries(
        allocation_facility, monkeypatch, mode):
    config, module, args, scenario, events, children = allocation_facility
    scenario['mode'] = mode
    if mode in ('timeout', 'pre-ready-cancel'):
        args.timeout = 2
    if mode == 'ignore-cancel':
        monkeypatch.setattr(module, '_ROLE_STOP_GRACE_SECONDS', 0.1)
    if mode == 'negative-cache':
        monkeypatch.setattr(module, '_ROLE_STOP_GRACE_SECONDS', 1.0)
    result = module.run_allocation(args, config)
    rows = [json.loads(line) for line in events.read_text().splitlines()]
    if mode in ('complete', 'negative-cache', 'missing-cs', 'nonzero-cs'):
        assert result['status'] == 'STOPPED' and result['execution'] == 'COMPLETE'
        assert result['failure'] is None and result['oracle'] == 'NOT_RUN'
        launches = [row[1] for row in rows if row[0] == 'role']
        assert launches == [module.management_role_id('nfd', config['nodes'][0]['id']),
                            'controller', 'authority', 'repo', 'p0', 'p1', 'requester']
        assert rows.index(['routes']) < rows.index(['role', 'controller'])
        assert rows.index(['audit', 'controller']) < rows.index(['role', 'authority'])
        expected_stop_order = list(reversed(launches[:-1]))
        assert [row[1] for row in rows if row[0] == 'stopped'] == expected_stop_order
        assert result['role_stop_requests'] == [dict(role_id=role, status='EXITED')
                                                for role in expected_stop_order]
    else:
        assert result['execution'] in ('FAILED', 'INTERRUPTED') and result['failure']
        if mode in ('wrong-ready', 'service-fail', 'service-degraded', 'audit-fail'):
            assert ['role', 'requester'] not in rows
        if mode == 'audit-fail':
            assert result['status'] == 'UNKNOWN'
        if mode == 'shutdown-crash':
            assert result['status'] == 'STOPPED'
            assert result['failure'].startswith('ALLOCATION_ROLE_FAILED:')
        if mode == 'pre-entry-fail':
            assert result['status'] == 'STOPPED' and result['execution'] == 'FAILED'
            assert not (args.deployment.parent / 'actors/controller/receipt.json').exists()
            assert ['role', 'requester'] not in rows
        if mode == 'pre-ready-cancel':
            assert result['role_stop_requests'][0] == dict(role_id='controller', status='EXITED')
            assert ['role', 'requester'] not in rows
        if mode == 'ignore-cancel':
            assert result['failure'] == 'ALLOCATION_ROLE_STOP_GRACE_EXPIRED:p1'
            assert result['role_stop_requests'] == [dict(role_id='p1', status='GRACE_EXPIRED')]
    assert all(item['status'] == 'ZERO' for item in result['cleanup'])
    for row in result['launches']:
        # The deadline can expire after durable launch intent but before Popen.
        if row.get('spawn_failed'):
            assert mode == 'timeout' and result['failure'] == 'ALLOCATION_TIMEOUT'
            assert row is result['launches'][-1] and 'proof' not in row
            assert dict(id=row['id'], status='ZERO') in result['cleanup']
        else:
            assert module.cluster.owned_state(row['proof']) == 'EXITED'
    assert all(child.poll() is not None for child in children)
    target = args.deployment.parent / 'allocation.json'
    before = target.read_bytes()
    count = len(children)
    with pytest.raises(module.cluster.ClusterError, match='ALLOCATION_BOOT_ALREADY_ENTERED'):
        module.run_allocation(args, config)
    assert len(children) == count and target.read_bytes() == before


@pytest.mark.parametrize('mode', ['missing-cs', 'nonzero-cs'])
def test_repo_benchmark_checks_cache_before_starting_actors(allocation_facility, mode):
    config, module, args, scenario, events, children = allocation_facility
    config['operation'] = 'repo-benchmark'
    scenario['mode'] = mode
    result = module.run_allocation(args, config)
    assert result['execution'] == 'FAILED'
    assert result['failure'] == 'ALLOCATION_HOST_AUDIT_CS_NOT_ZERO:' + config['nodes'][0]['id']
    rows = [json.loads(line) for line in events.read_text().splitlines()]
    assert ['role', 'requester'] not in rows and ['role', 'repo'] not in rows
    assert all(item['status'] == 'ZERO' for item in result['cleanup'])
    assert all(child.poll() is not None for child in children)


@pytest.mark.parametrize('marker', ['cancelled', 'symlink', 'malformed'])
def test_allocation_preserves_existing_cancellation_before_role_entry(allocation_facility, marker):
    config, module, args, _, events, children = allocation_facility
    role = module._roles(config)[0]
    root = module._receipt_path(args, role).parent / 'runtime' / config['deployment_id']
    module.cluster._private_directory(root)
    target = root / 'cancel.json'
    if marker == 'symlink':
        original = root / 'original.json'
        module.write_json(original, {'boot_id': args.boot_id})
        target.symlink_to(original)
    elif marker == 'malformed':
        target.write_text('{')
        target.chmod(0o600)
    else:
        module.write_json(target, {'boot_id': args.boot_id})
    before = target.read_bytes()
    result = module.run_allocation(args, config)
    assert result['execution'] == 'FAILED' and result['failure']
    assert target.read_bytes() == before
    assert target.is_symlink() == (marker == 'symlink')
    rows = [json.loads(line) for line in events.read_text().splitlines()]
    assert ['role', 'requester'] not in rows
    assert all(child.poll() is not None for child in children)


def test_allocation_route_owner_reuses_finite_native_management(allocation_facility):
    config, module, args, _, events, children = allocation_facility
    args.routes_only = True
    result = module.run_allocation(args, config)
    assert result['status'] == 'STOPPED' and result['execution'] == 'COMPLETE'
    assert [role['kind'] for role in result['roles']] == ['nfdc']
    assert [json.loads(line)[0] for line in events.read_text().splitlines()] == ['role']
    assert all(child.poll() is not None for child in children)


@pytest.mark.parametrize('mode', ['disjoint', 'alias-sharing', 'declared-sharing', 'gpu-wrong-binding',
                                  'relative-disjoint', 'relative-alias-sharing',
                                  'relative-declared-sharing'])
def test_allocation_uses_observed_physical_gpu_map_before_native_launch(allocation_facility, mode):
    config, module, args, scenario, events, children = allocation_facility
    relative = mode.startswith('relative-')
    mode = mode[len('relative-'):] if relative else mode
    scenario['mode'] = mode
    config['platform']['slurm']['gpu']['count'] = 2
    config['nodes'][0]['gpu_devices'] = ['3', '5'] if mode == 'disjoint' else ['3', 'GPU-3333-abcd']
    first = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    second = next(actor for actor in config['actors'] if actor['id'] == 'p1')
    first['resources']['gpu_devices'] = ['3']
    second['resources']['gpu_devices'] = ['5'] if mode == 'disjoint' else ['GPU-3333-abcd']
    if relative:
        config['nodes'][0]['gpu_devices'] = ['allocated:0', 'allocated:1' if mode == 'disjoint' else '3']
        first['resources']['gpu_devices'] = ['allocated:0']
        second['resources']['gpu_devices'] = ['allocated:1'] if mode == 'disjoint' else ['3']
    first['resources']['allow_sharing'] = second['resources']['allow_sharing'] = mode == 'declared-sharing'
    module.cluster.write_json(args.deployment, config)
    args.configuration_sha256 = hashlib.sha256(
        json.dumps(config, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
    result = module.run_allocation(args, config)
    rows = [json.loads(line) for line in events.read_text().splitlines()]
    assert rows[0] == ['gpu', config['nodes'][0]['id']]
    if mode in ('alias-sharing', 'gpu-wrong-binding'):
        assert result['execution'] == 'FAILED'
        expected = 'SHARING_NOT_ALLOWED' if mode == 'alias-sharing' else 'OBSERVATION_MISMATCH'
        assert expected in result['failure']
        assert not any(row[0] == 'role' for row in rows)
    else:
        assert result['execution'] == 'COMPLETE' and result['status'] == 'STOPPED'
        for actor_id in ('p0', 'p1'):
            command = next(child.allocation_argv for child in children
                           if '--actor' in child.allocation_argv and
                           child.allocation_argv[child.allocation_argv.index('--actor') + 1] == actor_id)
            assert '--gpus-per-node=2' in command and '--gpu-bind=none' in command


def test_allocation_maximum_actor_and_node_identifiers_remain_cleanup_owned(allocation_facility):
    config, module, args, _, _, children = allocation_facility
    node_id = 'n' * 128
    config['nodes'][0]['id'] = node_id
    for actor in config['actors']:
        actor['node'] = node_id
        if actor['id'] == 'p0':
            actor['id'] = 'p' * 128
    module.cluster.write_json(args.deployment, config)
    args.configuration_sha256 = hashlib.sha256(
        json.dumps(config, sort_keys=True, separators=(',', ':')).encode()).hexdigest()
    result = module.run_allocation(args, config)
    assert result['status'] == 'STOPPED' and result['execution'] == 'COMPLETE'
    assert all(len(row['id']) <= 128 for row in result['launches'])
    assert all(item['status'] == 'ZERO' for item in result['cleanup'])
    assert all(child.poll() is not None for child in children)


def test_resident_cpu_partition_uses_observed_ids_and_preserves_gpu_overlap(node_container):
    config, container, _, _, _ = node_container
    allocation = importlib.import_module('_spec217_ops.allocation')
    node = config['nodes'][0]
    residents = [actor for actor in config['actors'] if not actor['external']]
    for actor in residents:
        actor['resources']['allow_sharing'] = False
    node['cpus'] = 1 + sum(actor['resources']['cpus'] for actor in residents)
    observed = set(range(32, 32 + node['cpus']))
    sets = [container.role_cpu_affinity(config, node, None, 'nfd', observed)]
    for actor in residents:
        sets.append(container.role_cpu_affinity(config, node, actor, None, observed))
        step = allocation.step_arguments(config, actor)
        assert '--overlap' in step and '--cpu-bind=threads' in step
        assert '--cpus-per-task=' + str(node['cpus']) in step
    assert set.union(*sets) == observed
    assert sum(map(len, sets)) == len(observed)
    assert container.role_cpu_affinity(config, node, None, 'nfdc', observed) == sets[0]
    assert container.role_cpu_affinity(config, node, None, 'gpu-probe', observed) is None
    with pytest.raises(container.cluster.ClusterError, match='CPU_POOL_TOO_SMALL'):
        container.role_cpu_affinity(config, node, residents[0], None, {32})
    node['cpus'] = 1
    with pytest.raises(container.cluster.ClusterError, match='CPU_SHARING_NOT_AUTHORIZED'):
        container.role_cpu_affinity(config, node, residents[0], None, {32})
    for actor in residents:
        actor['resources']['allow_sharing'] = True
        actor['resources']['gpu_devices'] = ['allocated:0']
    for actor in residents:
        assert container.role_cpu_affinity(config, node, actor, None, {32}) == {32}
        step = allocation.step_arguments(config, actor, {'devices': [{'uuid': 'GPU-aaaa-bbbb'}]})
        assert '--overlap' in step and '--gpus-per-node=1' in step
        assert [arg for arg in step if arg.startswith('--cpu-bind=')] == ['--cpu-bind=none']


def test_slurm_cpu_budget_reserves_managed_forwarder(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config = _tiger_config(root, config)
    node = config['nodes'][0]
    node['cpus'] = sum(actor['resources']['cpus'] for actor in config['actors']
                       if not actor.get('external', False))
    with pytest.raises(parser.DeploymentConfigError, match='CPU overcommit'):
        parser.load_deployment(write_config(root, config))
    node['cpus'] += 1
    parser.load_deployment(write_config(root, config))


def test_allocation_step_gpu_reservation_does_not_infer_slurm_mask_numbers(node_container):
    config, _, _, _, _ = node_container
    module = importlib.import_module('_spec217_ops.allocation')
    actor = copy.deepcopy(next(actor for actor in config['actors'] if actor['id'] == 'p0'))
    actor['resources']['gpu_devices'] = ['3', 'GPU-5555-abcd']
    observed = {'devices': [{'physical_id': '3', 'uuid': 'GPU-3333-abcd'},
                            {'physical_id': '5', 'uuid': 'GPU-5555-abcd'}]}
    command = module.step_arguments(config, actor, observed)
    assert '--gpus-per-node=2' in command and '--gpu-bind=none' in command
    assert module._gpu_slots(actor, observed) == [0, 1]
    actor['resources']['gpu_devices'] = ['5']
    assert '--gpu-bind=none' in module.step_arguments(config, actor, observed)
    assert module._gpu_slots(actor, observed) == [1]
    actor['resources']['gpu_devices'] = ['3', 'GPU-3333-abcd']
    with pytest.raises(module.cluster.ClusterError, match='GPU_NOT_UNIQUELY_ALLOCATED'):
        module.step_arguments(config, actor, observed)
    actor['resources']['gpu_devices'] = ['7']
    with pytest.raises(module.cluster.ClusterError, match='GPU_NOT_UNIQUELY_ALLOCATED'):
        module.step_arguments(config, actor, observed)
    actor['resources']['gpu_devices'] = []
    assert '--gres=none' in module.step_arguments(config, actor)
    actor['resources']['gpu_devices'] = ['GPU-not-a-scheduler-slot']
    with pytest.raises(module.cluster.ClusterError, match='GPU_SELECTOR_INVALID'):
        module.step_arguments(config, actor)
    actor['resources']['gpu_devices'] = ['0', '00']
    with pytest.raises(module.cluster.ClusterError, match='GPU_SELECTOR_INVALID'):
        module.step_arguments(config, actor, observed)


@pytest.mark.parametrize('selectors, expected', [
    (['allocated:0'], [0]), (['allocated:1'], [1]),
    (['allocated:1', 'allocated:0'], [1, 0]),
    (['allocated:0', '3'], 'GPU_NOT_UNIQUELY_ALLOCATED'),
    (['allocated:1', 'GPU-5555-abcd'], 'GPU_NOT_UNIQUELY_ALLOCATED'),
    (['allocated:2'], 'GPU_NOT_UNIQUELY_ALLOCATED'),
    (['allocated:00'], 'GPU_SELECTOR_INVALID'), (['allocated:-1'], 'GPU_SELECTOR_INVALID'),
    (['allocated:64'], 'GPU_SELECTOR_INVALID'), (['allocated:'], 'GPU_SELECTOR_INVALID'),
])
def test_allocation_relative_gpu_slots_require_observed_unique_devices(node_container, selectors, expected):
    config, _, _, _, _ = node_container
    module = importlib.import_module('_spec217_ops.allocation')
    actor = copy.deepcopy(next(actor for actor in config['actors'] if actor['id'] == 'p0'))
    actor['resources']['gpu_devices'] = selectors
    observed = {'devices': [{'physical_id': '3', 'uuid': 'GPU-3333-abcd'},
                            {'physical_id': '5', 'uuid': 'GPU-5555-abcd'}]}
    if isinstance(expected, list):
        assert '--gpu-bind=none' in module.step_arguments(config, actor, observed)
        assert module._gpu_slots(actor, observed) == expected
        with pytest.raises(module.cluster.ClusterError, match='GPU_OBSERVATION_REQUIRED'):
            module.step_arguments(config, actor)
    else:
        with pytest.raises(module.cluster.ClusterError, match=expected):
            module.step_arguments(config, actor, observed)


@pytest.mark.parametrize('selector, valid', [
    ('allocated:0', True), ('allocated:1', False), ('allocated:00', False),
    ('allocated:-1', False), ('allocated:64', False), ('allocated:', False),
])
def test_relative_gpu_configuration_is_slurm_only_and_reservation_bounded(ops, deployment, selector, valid):
    parser, _ = ops
    root, config = deployment
    config['nodes'][0]['gpu_devices'] = [selector]
    path = write_config(root, config)
    with pytest.raises(parser.DeploymentConfigError, match='allocation-relative'):
        parser.load_deployment(path)
    config = _tiger_config(root, config)
    config['platform']['slurm']['gpu']['count'] = 1
    before = sorted(str(item.relative_to(root)) for item in root.rglob('*'))
    path = write_config(root, config)
    if valid:
        assert parser.load_deployment(path)['nodes'][0]['gpu_devices'] == [selector]
    else:
        with pytest.raises(parser.DeploymentConfigError, match='allocation-relative'):
            parser.load_deployment(path)
    assert sorted(str(item.relative_to(root)) for item in root.rglob('*')) == before




def test_external_requester_is_rejected_before_any_allocation_process(allocation_facility):
    config, module, args, _, events, children = allocation_facility
    requester = next(actor for actor in config['actors'] if actor['kind'] == 'requester')
    requester['external'] = True
    with pytest.raises(module.cluster.ClusterError, match='OWNED_FINITE_REQUESTER_REQUIRED'):
        module.run_allocation(args, config)
    assert not events.exists() and not children


def test_external_requester_window_owns_services_and_closes_without_requester(allocation_facility):
    config, module, args, _, events, children = allocation_facility
    requester = next(actor for actor in config['actors'] if actor['kind'] == 'requester')
    requester['external'] = True
    config['service_window_seconds'] = args.timeout
    with pytest.raises(module.cluster.ClusterError, match='SERVICE_WINDOW_EXCEEDS_BUDGET'):
        module.run_allocation(args, config)
    assert not events.exists() and not children

    config['service_window_seconds'] = 1
    result = module.run_allocation(args, config)
    assert result['status'] == 'STOPPED'
    assert result['execution'] == 'COMPLETE' and result['failure'] is None
    assert result['readiness'] == 'OWNED_SERVICES_READY'
    window = module._private_json(args.deployment.parent / 'service-window.json')
    assert result['service_window'] == window
    assert window['seconds'] == 1 and window['job_id'] == '12345'
    assert window['boot_id'] == args.boot_id and window['configuration_sha256'] == args.configuration_sha256
    rows = [json.loads(line) for line in events.read_text().splitlines()]
    assert ['role', requester['id']] not in rows
    assert ['audit', 'final'] in rows
    assert all(item['status'] == 'ZERO' and not item.get('forced') for item in result['cleanup'])
    assert all(child.poll() is not None for child in children)


@pytest.mark.parametrize('case', ['valid', 'owned-requester', 'missing-provider-root',
                                  'workstation-provider', 'provider-without-edge'])
def test_slurm_external_window_binds_provider_source_cache(ops, deployment, case):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    requester = next(actor for actor in config['actors'] if actor['kind'] == 'requester')
    if case != 'owned-requester':
        for field in ('node', 'credential_home', 'resources', 'parameters'):
            requester.pop(field, None)
        requester['external'] = True
        config['requester'] = {}
    config['service_window_seconds'] = 10
    config['requester_edge'] = dict(node=config['nodes'][0]['id'], peer_ipv4='192.0.2.2')
    config['platform']['source_cache_objects'] = '/var/tmp/edge-local-objects'
    providers = [actor for actor in config['actors'] if actor['kind'] == 'provider']
    if case != 'missing-provider-root':
        for actor in providers:
            actor.setdefault('parameters', {})['cache-compatibility-source-dir'] = '/remote/source-cache'
    if case in ('workstation-provider', 'provider-without-edge'):
        config['actors'].append(dict(id='text-provider', kind='provider', identity='/test/text',
                                     external=True))
    if case == 'workstation-provider':
        peer = copy.deepcopy(config['nodes'][0])
        peer.update(id='peer', host='allocation-node-1')
        peer['nfd'].update(socket='/remote/peer-nfd.sock', address='192.0.2.3')
        config['nodes'].append(peer)
    if case == 'provider-without-edge':
        del config['requester_edge']
    path = write_config(root, config)
    invalid = {
        'owned-requester': 'requires an external Requester',
        'missing-provider-root': 'explicit Provider cache root',
        'provider-without-edge': 'external Provider requires one workstation Provider',
    }
    if case in invalid:
        with pytest.raises(parser.DeploymentConfigError, match=invalid[case]):
            parser.load_deployment(path)
    else:
        frozen = parser.load_deployment(path)
        assert frozen['requester_edge'] == config['requester_edge']
        actor = next(actor for actor in frozen['actors'] if actor['kind'] == 'provider')
        container = importlib.import_module('_spec217_ops.container')
        overlays = container._source_cache_overlays(frozen, actor['kind'], actor)
        assert overlays == {Path('/remote/source-cache/objects'): Path('/var/tmp/edge-local-objects')}
        if case == 'workstation-provider':
            external = next(actor for actor in frozen['actors'] if actor['id'] == 'text-provider')
            assert set(external) == {'id', 'kind', 'identity', 'external'}
            routes = frozen['network']['routes']
            for identity in (requester['identity'], external['identity']):
                assert {'from': 'peer', 'to': config['requester_edge']['node'],
                        'prefix': identity} in routes


def _gpu_event(config, args, role_id, visible=None, visibility='0,1'):
    return dict(event='NDNSF_DI_GPU_PROBE', schema='ndnsf-di-gpu-probe-v1',
        boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
        release_sha256=args.release_sha256, role_id=role_id, job_id='12345', step_id='3',
        step_gpus='2,6', device_order='PCI_BUS_ID', host=config['nodes'][0]['host'],
        visibility=visibility, visible_uuids=visible or ['GPU-3333-abcd', 'GPU-1111-abcd'],
        inventory=[dict(physical_id='1', uuid='GPU-1111-abcd'), dict(physical_id='3', uuid='GPU-3333-abcd')])


def _write_node_gpu_observation(config, container, frozen):
    args = _role_args(config, frozen, actor='p0')
    event = _gpu_event(config, args, container.management_role_id('gpu-probe', 'local'))
    with pytest.MonkeyPatch.context() as scope:
        scope.setenv('SLURM_JOB_ID', '12345')
        observed = container.read_gpu_probe(json.dumps(event), args, config['nodes'][0],
                                            event['role_id'], 2)
    path = frozen.parent / 'nodes/local/gpu-allocation.json'
    container.cluster.write_json(path, observed)
    return path


def test_gpu_roles_receive_distinct_declared_uuid_subsets_of_full_step(node_container):
    config, container, frozen, capture, run = node_container
    config['platform']['slurm']['gpu']['count'] = 2
    config['nodes'][0]['gpu_devices'] = ['allocated:0', 'allocated:1']
    for actor_id, selector, uuid in [('p0', 'allocated:0', 'GPU-3333-abcd'),
                                     ('p1', 'allocated:1', 'GPU-1111-abcd')]:
        actor = next(item for item in config['actors'] if item['id'] == actor_id)
        actor['resources']['gpu_devices'] = [selector]
        _write_node_gpu_observation(config, container, frozen)
        result = run('--actor', actor_id,
                     environment={'CUDA_VISIBLE_DEVICES': '0,1', 'SLURM_STEP_GPUS': '2,6'})
        assert result.returncode == 0, result.stderr
        values = dict(line.split('=', 1) for line in
                      json.loads(capture.read_text())['envfile'].splitlines())
        assert values['CUDA_VISIBLE_DEVICES'] == uuid
        assert values['SLURM_STEP_GPUS'] == '2,6'


@pytest.mark.parametrize('mutation', ['missing', 'mode', 'job', 'config'])
def test_gpu_wrapper_rejects_unadmitted_observation_before_image_staging(node_container, mutation):
    config, container, frozen, capture, run = node_container
    config['platform']['slurm']['gpu']['count'] = 2
    config['nodes'][0]['gpu_devices'] = ['allocated:0', 'allocated:1']
    next(item for item in config['actors'] if item['id'] == 'p0')['resources']['gpu_devices'] = ['allocated:1']
    path = _write_node_gpu_observation(config, container, frozen)
    if mutation == 'missing':
        path.unlink()
    elif mutation == 'mode':
        path.chmod(0o644)
    else:
        record = json.loads(path.read_text())
        key = 'job_id' if mutation == 'job' else 'configuration_sha256'
        record['native_probe'][key] = 'foreign'
        container.cluster.write_json(path, record)
    result = run('--actor', 'p0',
                 environment={'CUDA_VISIBLE_DEVICES': '0,1', 'SLURM_STEP_GPUS': '2,6'})
    assert result.returncode != 0
    assert not capture.exists()
    assert not (frozen.parent.parent / 'image-cache').exists()


def test_gpu_probe_wrapper_uses_exact_native_tool_without_nfd_or_model_mount(node_container):
    config, _, frozen, capture, run = node_container
    config['platform']['slurm']['gpu']['count'] = 2
    Path(config['nodes'][0]['nfd']['socket']).unlink()
    result = run('--management', 'gpu-probe', '--node', 'local', workload=None,
                 environment={'CUDA_VISIBLE_DEVICES': '0,1', 'SLURM_STEP_GPUS': '2,6'})
    assert result.returncode == 0, result.stderr
    item = json.loads(capture.read_text())
    assert '--nv' in item['argv']
    assert item['argv'][-3:] == [str(Path(config['release']['prefix']) /
        'libexec/ndnsf-di/ndnsf-di-device-query'), '--count', '2']
    binds = [item['argv'][index + 1] for index, value in enumerate(item['argv']) if value == '--bind']
    assert not any(config['nodes'][0]['nfd']['socket'] in bind for bind in binds)
    assert not any(path in bind for path in config['model'].values() for bind in binds)
    assert 'CUDA_DEVICE_ORDER=PCI_BUS_ID\n' in item['envfile']
    assert 'NDNSF_DEPLOYMENT_RELEASE_SHA256=' in item['envfile']
    assert frozen.exists()


@pytest.mark.parametrize('distributed', [False, True])
@pytest.mark.parametrize('reference', ['quiet', 'source', 'descriptor'])
@pytest.mark.parametrize('fixed_tokens', [False, True])
def test_post_job_oracle_wrapper_uses_fixed_cpu_workload_and_exact_read_only_files(
        node_container, distributed, reference, fixed_tokens):
    config, container, frozen, capture, run = node_container
    owner = importlib.import_module('_spec217_ops.allocation')
    config['nodes'][0]['host'] = 'compute-a'
    if distributed:
        config['requester']['turns'][0]['checkpoint_output_file'] = str(frozen.parent / 'checkpoint.json')
        second = copy.deepcopy(config['nodes'][0])
        second.update(id='second', host='compute-b')
        config['nodes'].append(second)
        next(actor for actor in config['actors'] if actor['id'] == 'p1')['node'] = 'second'
        for actor in config['actors']:
            if actor['kind'] == 'provider':
                actor['resources']['gpu_devices'] = ['0']
    Path(config['nodes'][0]['nfd']['socket']).unlink()
    args = SimpleNamespace(deployment=frozen)
    # File payloads are irrelevant to mount/argv checks. The production native
    # oracle's independent C++ fixtures own receipt/result admission assertions.
    for filename in ('allocation.json', 'operation.json'):
        container.cluster.write_json(frozen.parent / filename, {})
    for node in config['nodes']:
        directory = frozen.parent / 'nodes' / node['id']
        container.cluster.write_json(directory / 'host-audit-final.json', {})
        container.cluster.write_json(directory / 'gpu-allocation.json', {})
    for role in owner._roles(config):
        container.cluster.write_json(owner._receipt_path(args, role), {})
        container.cluster.write_json(frozen.parent / 'nodes' / role['node'] /
                                      ('host-audit-' + role['id'] + '.json'), {})
    for actor in config['actors']:
        if actor['kind'] not in ('requester', 'provider'):
            continue
        runtime = frozen.parent / 'actors' / actor['id'] / 'runtime' / config['deployment_id']
        container.cluster.write_json(runtime / (actor['id'] + '-statistics.jsonl'), {})
        if actor['kind'] == 'requester':
            container.cluster.write_json(runtime / (actor['id'] + '.json'), {})
    for turn in config['requester']['turns']:
        for key in ('input_file', 'options_file', 'output_file', 'checkpoint_output_file'):
            if key in turn and not Path(turn[key]).exists():
                container.cluster.write_json(Path(turn[key]), {})
    extra, reference_files = [], []
    environment = {'SLURM_JOB_ID': '', 'SLURM_STEP_ID': ''}
    if reference != 'quiet':
        config['nodes'][0]['host'] = socket.gethostname()
        environment = {'SLURM_JOB_ID': '12345', 'SLURM_STEP_ID': '3'}
        source = config['requester']['catalog']['source']
        reference_files.append(Path(source['file']))
        requester = next(actor for actor in config['actors'] if actor['kind'] == 'requester')
        journal_key = Path(requester['credential_home']) / 'checkpoint-verification.key'
        journal_key.write_bytes(b'k' * 32)
        journal_key.chmod(0o600)
        config['requester'].setdefault('conversation', {})['journal'] = {
            'keys': [{'file': str(journal_key)}]}
        reference_files.append(journal_key)
        extra = ['--model-reference']
        if reference == 'descriptor':
            descriptor = frozen.parent / 'reference-source.json'
            container.cluster.write_json(descriptor, {
                'schema': 'ndnsf-di-model-reference-source-v1', 'source': dict(source)})
            source.pop('file')
            reference_files.append(descriptor)
            extra = ['--model-reference-source', str(descriptor)]
    if fixed_tokens:
        extra += ['--require-fixed-role-conversation', '32', '32']
    result = run('--management', 'oracle', '--node', 'local', workload=None,
                 *extra, environment=environment)
    assert result.returncode == 0, result.stderr
    item = json.loads(capture.read_text())
    expected = [str(Path(config['release']['prefix']) / 'bin/multiturn-oracle'),
                '--deployment-state', str(frozen.parent / 'allocation.json'), '--require-multi-token']
    if reference != 'quiet':
        expected.append('--model-reference')
        if reference == 'descriptor':
            expected += ['--model-reference-source', str(descriptor)]
    if fixed_tokens:
        expected += ['--require-fixed-role-conversation', '32', '32']
    if distributed:
        expected.append('--require-distributed-gpu')
    assert item['argv'][-len(expected):] == expected
    assert '--nv' not in item['argv']
    if reference == 'quiet':
        assert 'SLURM_JOB_ID=' not in item['envfile']
    binds = [item['argv'][index + 1] for index, value in enumerate(item['argv']) if value == '--bind']
    writable = [value for value in binds if value.endswith(':rw')]
    assert len(writable) == 2  # Verifier HOME and its own evidence only.
    assert str(frozen.parent) + ':' + str(frozen.parent) + ':ro' not in binds
    assert str(frozen.parent / 'allocation.json') + ':' + str(frozen.parent / 'allocation.json') + ':ro' in binds
    if distributed:
        checkpoint = config['requester']['turns'][0]['checkpoint_output_file']
        assert checkpoint + ':' + checkpoint + ':ro' in binds
    allowed_reference_paths = {str(path) for path in reference_files}
    assert not any(path in bind for path in config['model'].values()
                   if path not in allowed_reference_paths for bind in binds)
    assert not any(bind.split(':')[0] == actor['credential_home']
                   for actor in config['actors'] for bind in binds)
    for path in reference_files:
        assert str(path) + ':' + str(path) + ':ro' in binds
    if reference != 'quiet':
        refused = run('--management', 'oracle', '--node', 'local', *extra, workload=None,
                      environment={'SLURM_JOB_ID': ''})
        assert refused.returncode != 0
        assert 'CONTAINER_MODEL_REFERENCE_REQUIRES_SLURM' in refused.stderr
        journal_key.chmod(0o644)
        refused = run('--management', 'oracle', '--node', 'local', *extra, workload=None,
                      environment=environment)
        assert refused.returncode != 0
        assert 'CONTAINER_REFERENCE_KEY_NOT_PRIVATE' in refused.stderr
        journal_key.chmod(0o600)
    assert not any(config['nodes'][0]['nfd']['socket'] in bind for bind in binds)
    blocked = run('--management', 'oracle', '--node', 'local', workload=('/bin/true',),
                  environment={'SLURM_JOB_ID': ''})
    assert blocked.returncode != 0 and 'CONTAINER_ORACLE_WORKLOAD_FIXED' in blocked.stderr


def test_management_oracle_binds_deepseek_reference_and_capture_files(node_container):
    config, container, frozen, capture, run = node_container
    owner = importlib.import_module('_spec217_ops.allocation')
    config['nodes'][0]['host'] = socket.gethostname()
    environment = {'SLURM_JOB_ID': '12345', 'SLURM_STEP_ID': '3'}
    args = SimpleNamespace(deployment=frozen)
    for filename in ('allocation.json', 'operation.json'):
        container.cluster.write_json(frozen.parent / filename, {})
    for node in config['nodes']:
        container.cluster.write_json(frozen.parent / 'nodes' / node['id'] /
                                     'host-audit-final.json', {})
        container.cluster.write_json(frozen.parent / 'nodes' / node['id'] /
                                     'gpu-allocation.json', {})
    for role in owner._roles(config):
        container.cluster.write_json(owner._receipt_path(args, role), {})
        container.cluster.write_json(frozen.parent / 'nodes' / role['node'] /
                                     ('host-audit-' + role['id'] + '.json'), {})
    # Frozen deepseek tensor reference: index + one tensor payload directory.
    reference = frozen.parent / 'reference'
    (reference / 'tensors/main').mkdir(parents=True)
    (reference / 'tensors/main/step-0.bin').write_bytes(b'\0' * 16)
    index = reference / 'index.json'
    container.cluster.write_json(index, {'schema': 'fixture-reference'})
    # Requester runtime evidence: configuration, statistics and turn files.
    requester_id = next(actor['id'] for actor in config['actors']
                        if actor['kind'] == 'requester')
    runtime = frozen.parent / 'actors' / requester_id / 'runtime' / config['deployment_id']
    runtime.mkdir(parents=True)
    container.cluster.write_json(runtime / (requester_id + '.json'), {})
    statistics = frozen.parent / 'statistics/requester.jsonl'
    statistics.parent.mkdir()
    statistics.write_text('{}\n')
    config['requester']['statistics_file'] = str(statistics)
    for turn in config['requester']['turns']:
        for field in ('input_file', 'options_file', 'output_file'):
            path = Path(turn[field])
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('{}\n')
    # Provider statistics and their capture logs are the compared evidence.
    capture_files = []
    for actor in config['actors']:
        if actor['kind'] != 'provider':
            continue
        directory = frozen.parent / 'statistics'
        directory.mkdir(exist_ok=True)
        path = directory / (actor['id'] + '.jsonl')
        path.write_text('{}\n')
        complete = Path(str(path) + '.kv-complete')
        complete.write_text('{}\n')
        actor.setdefault('parameters', {})['statistics-file'] = str(path)
        capture_files += [path, complete]
    result = run('--management', 'oracle', '--node', 'local',
                 '--deepseek-reference-index', str(index), workload=None,
                 environment=environment)
    assert result.returncode == 0, result.stderr
    item = json.loads(capture.read_text())
    expected = [str(Path(config['release']['prefix']) / 'bin/multiturn-oracle'),
                '--deployment-state', str(frozen.parent / 'allocation.json'),
                '--require-multi-token', '--deepseek-reference-index', str(index)]
    assert item['argv'][-len(expected):] == expected
    binds = [item['argv'][index + 1] for index, value in enumerate(item['argv'])
             if value == '--bind']
    for path in [reference, statistics, runtime / (requester_id + '.json')] + capture_files:
        assert str(path) + ':' + str(path) + ':ro' in binds, path
    assert str(frozen.parent) + ':' + str(frozen.parent) + ':ro' not in binds
    # Missing capture evidence fails before any container is started.
    Path(str(capture_files[-1])).unlink()
    refused = run('--management', 'oracle', '--node', 'local',
                  '--deepseek-reference-index', str(index), workload=None,
                  environment=environment)
    assert refused.returncode != 0
    assert 'CONTAINER_DEEPSEEK_CAPTURE_MISSING' in refused.stderr


def test_gpu_native_mapping_uses_uuid_instead_of_slurm_or_nvml_number_equality(node_container, monkeypatch):
    config, container, frozen, _, _ = node_container
    config['platform']['slurm']['gpu']['count'] = 2
    args = _role_args(config, frozen)
    monkeypatch.setenv('SLURM_JOB_ID', '12345')
    role = container.management_role_id('gpu-probe', config['nodes'][0]['id'])
    record = _gpu_event(config, args, role)
    result = container.read_gpu_probe('platform warning\n' + json.dumps(record), args,
                                       config['nodes'][0], role, 2)
    assert record['step_gpus'] == '2,6'
    assert [item['physical_id'] for item in result['devices']] == ['3', '1']
    actor = {'id': 'provider', 'resources': {'gpu_devices': ['3', 'GPU-1111-abcd']}}
    assert container.gpu_slots(actor, result) == [0, 1]
    path = frozen.parent / 'nodes' / config['nodes'][0]['id'] / 'gpu-allocation.json'
    container.cluster.write_json(path, result)
    assert container.load_gpu_allocation(path, args, config, config['nodes'][0]) == result
    result['devices'].reverse()
    container.cluster.write_json(path, result)
    with pytest.raises(container.cluster.ClusterError, match='GPU_ALLOCATION_MISMATCH'):
        container.load_gpu_allocation(path, args, config, config['nodes'][0])


@pytest.mark.parametrize('mutation', ['boot_id', 'configuration_sha256', 'release_sha256', 'job_id',
    'role_id', 'device_order', 'visibility', 'host', 'step_id', 'duplicate-event',
    'visible-count', 'duplicate-visible', 'duplicate-inventory', 'missing-uuid'])
def test_gpu_native_observation_rejects_wrong_binding_or_ambiguous_identity(node_container, monkeypatch, mutation):
    config, container, frozen, _, _ = node_container
    args = _role_args(config, frozen)
    monkeypatch.setenv('SLURM_JOB_ID', '12345')
    role = container.management_role_id('gpu-probe', config['nodes'][0]['id'])
    record = _gpu_event(config, args, role)
    if mutation == 'visible-count':
        record['visible_uuids'].pop()
    elif mutation == 'duplicate-visible':
        record['visible_uuids'][1] = record['visible_uuids'][0]
    elif mutation == 'duplicate-inventory':
        record['inventory'].append(dict(record['inventory'][0]))
    elif mutation == 'missing-uuid':
        record['inventory'].pop()
    elif mutation != 'duplicate-event':
        record[mutation] = 'wrong-binding'
    output = json.dumps(record)
    if mutation == 'duplicate-event':
        output += '\n' + output
    with pytest.raises(container.cluster.ClusterError, match='GPU_'):
        container.read_gpu_probe(output, args, config['nodes'][0], role, 2)


@pytest.mark.parametrize('mode', ['single', 'wrong-uuid', 'multi', 'reversed'])
def test_native_role_checks_actual_step_uuid_before_service_launch(node_container, monkeypatch, mode):
    config, container, frozen, _, run = node_container
    node = importlib.import_module('_spec217_ops.node')
    actor = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    multi = mode in ('multi', 'reversed')
    actor['resources']['gpu_devices'] = ['3', '1'] if multi else ['3']
    config['nodes'][0]['gpu_devices'] = ['3', '1']
    config['platform']['slurm']['gpu']['count'] = 2
    args = _role_args(config, frozen, actor='p0', timeout=2)
    _role_environment(monkeypatch, args, 'p0')
    monkeypatch.setenv('SLURM_STEP_GPUS', '2,6')
    visibility = '0,1' if multi else '0'
    monkeypatch.setenv('CUDA_VISIBLE_DEVICES', visibility)
    monkeypatch.setenv('LD_LIBRARY_PATH', '/image/runtime/libraries')
    record = _gpu_event(config, args, container.management_role_id('gpu-probe', 'local'))
    pool = container.read_gpu_probe(json.dumps(record), args, config['nodes'][0], record['role_id'], 2)
    container.cluster.write_json(frozen.parent / 'nodes/local/gpu-allocation.json', pool)
    assert run('--actor', 'p0', environment={'CUDA_VISIBLE_DEVICES': '0,1', 'SLURM_STEP_GPUS': '2,6'}).returncode == 0
    real_spawn = container.cluster._spawn
    real_launch = container.cluster._native_launch
    children = []

    def spawn(state, root, tag, kind, command, env, guard):
        if command[0].endswith('/ndnsf-di-device-query'):
            assert env['CUDA_DEVICE_ORDER'] == 'PCI_BUS_ID'
            assert env['LD_LIBRARY_PATH'] == '/image/runtime/libraries'
            assert env['NDNSF_DEPLOYMENT_RELEASE_SHA256'] == args.release_sha256
            uuids = ['GPU-3333-abcd', 'GPU-1111-abcd'] if multi else ['GPU-3333-abcd']
            if mode == 'wrong-uuid':
                uuids = ['GPU-1111-abcd']
            elif mode == 'reversed':
                uuids.reverse()
            event = _gpu_event(config, args, env['NDNSF_DEPLOYMENT_ACTOR_ID'], uuids, visibility)
            command = [sys.executable, '-c', 'import time; print(' + repr(json.dumps(event)) +
                       ',flush=True); time.sleep(0.03)']
        elif command[0].endswith('/ndnsf-identity-check'):
            command = [sys.executable, '-c', 'import time; time.sleep(0.03)']
        child, row = real_spawn(state, root, tag, kind, command, env, guard)
        children.append(child)
        return child, row

    def launch(current, owned_actor, root, state, **kwargs):
        _, env = real_launch(current, owned_actor, root, state, **kwargs)
        ready = dict(event='NDNSF_DEPLOYMENT_READY', identity=owned_actor['identity'],
            actor_id=owned_actor['id'], boot_id=args.boot_id, config_sha256=args.configuration_sha256,
            native_boot_id='controlled-native-role')
        code = ('import json,os,signal,time; item=' + repr(ready) +
                '; item["pid"]=os.getpid(); print(json.dumps(item),flush=True); '
                'time.sleep(0.1); os.kill(os.getppid(),signal.SIGTERM); time.sleep(60)')
        return [sys.executable, '-c', code], env

    monkeypatch.setattr(container.cluster, '_spawn', spawn)
    monkeypatch.setattr(container.cluster, '_native_launch', launch)
    result = node.run_role(args)
    assert result['status'] == 'STOPPED'
    if mode in ('wrong-uuid', 'reversed'):
        assert result['execution'] == 'FAILED' and 'STEP_GPU_UUID_MISMATCH' in result['failure']
        assert all(row['kind'] != 'provider' for row in result['launches'])
    else:
        assert result['execution'] == 'SERVICE_STOPPED' and result['failure'] is None
        assert [item['uuid'] for item in result['gpu_admission']['devices']] == (
            ['GPU-3333-abcd', 'GPU-1111-abcd'] if multi else ['GPU-3333-abcd'])
    assert all(child.poll() is not None for child in children)


@pytest.mark.parametrize('mode', ['observed', 'foreign-protected', 'unbound-survivor',
                                 'known-moved', 'wrong-namespace', 'wrong-binding',
                                 'wrong-cgroup', 'unreadable'])
def test_host_audit_correlates_real_pid_namespace_and_refuses_unknown(node_container, monkeypatch, mode):
    config, container, frozen, _, run = node_container
    assert run('--actor', 'p0').returncode == 0
    module = importlib.import_module('_spec217_ops.allocation')

    def unexpected_external_probe(*args, **kwargs):
        pytest.fail('ordinary inference process audit must not launch an NFD cache probe')

    monkeypatch.setattr(module.subprocess, 'run', unexpected_external_probe)
    args = _role_args(config, frozen, actor='p0', timeout=5)
    args.audit_node = config['nodes'][0]['id']
    args.observe_role = 'p0'
    monkeypatch.setenv('SLURM_JOB_ID', '12345')
    root = frozen.parent / 'audit-fixture' / config['deployment_id']
    container.cluster._private_directory(root)
    state = dict(schema='ndnsf-di-host-operation-v1', deployment_id=config['deployment_id'],
                 boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
                 evidence_root=str(root), status='STARTING', launches=[])
    env = dict(os.environ, NDNSF_DEPLOYMENT_ACTOR_ID='p0', NDNSF_DEPLOYMENT_BOOT_ID=args.boot_id,
               NDNSF_DEPLOYMENT_CONFIG_SHA256=args.configuration_sha256)
    child, row = container.cluster._spawn(state, root, 'p0', 'provider',
        [sys.executable, '-c', 'import time; time.sleep(60)'], env, lambda: None)
    actor = next(actor for actor in config['actors'] if actor['id'] == 'p0')
    receipt = dict(schema='ndnsf-di-node-role-v1', boot_id=args.boot_id,
        configuration_sha256=args.configuration_sha256, release_sha256=args.release_sha256,
        role_id='p0', role_kind='provider', node_id=actor['node'], job_id='12345', step_id='3',
        cleanup_scope='PID_NAMESPACE', launches=[row], pid_namespace=os.readlink('/proc/self/ns/pid'))
    if mode == 'wrong-namespace':
        receipt['pid_namespace'] = 'pid:[0]'
    if mode == 'wrong-binding':
        receipt['configuration_sha256'] = '0' * 64
    target = frozen.parent / 'actors/p0/receipt.json'
    container.cluster.write_json(target, receipt)
    original_read = Path.read_text
    after_observation = False

    def read_text(path, *argv, **kwargs):
        if str(path) == '/proc/self/cgroup':
            return '0::/slurm/job_12345/step_99\n'
        if str(path) == '/proc/' + str(child.pid) + '/cgroup':
            # This host is not Slurm. Only cgroup text is controlled; PID,
            # starttime, namespace, NSpid and environment are actual kernel data.
            wrong = mode == 'wrong-cgroup' or (mode == 'known-moved' and after_observation)
            return '0::/slurm/job_' + ('99999' if wrong else '12345') + '/step_3\n'
        return original_read(path, *argv, **kwargs)

    monkeypatch.setattr(Path, 'read_text', read_text)
    original_identity = module.process_identity

    def identity(pid):
        if mode == 'foreign-protected' and pid == os.getpid():
            raise PermissionError('controlled protected process outside Slurm job')
        if mode == 'unreadable' and pid == child.pid:
            raise PermissionError('controlled unreadable live process')
        proof = original_identity(pid)
        if after_observation and pid == child.pid and mode in ('unbound-survivor', 'known-moved'):
            proof['bindings'] = {}
        return proof

    monkeypatch.setattr(module, 'process_identity', identity)
    try:
        result = module.audit_node(args, config)
        if mode in ('observed', 'foreign-protected', 'unbound-survivor', 'known-moved'):
            assert result['status'] == 'OBSERVED'
            proof = result['native_process']
            assert proof['pid'] == child.pid and proof['nspid'][-1] == row['proof']['pid']
            assert proof['start_ticks'] == row['proof']['start_ticks']
            args.observe_role = None
            after_observation = True
            if mode == 'unbound-survivor':
                # Remove prior PID proof to exercise independent job-cgroup admission.
                (frozen.parent / 'nodes' / args.audit_node / 'host-audit-p0.json').unlink()
            final = module.audit_node(args, config)
            assert final['status'] == ('UNKNOWN' if mode == 'known-moved' else 'SURVIVORS')
        else:
            assert result['status'] == 'UNKNOWN' and result['failure']
    finally:
        container.cluster._close(state, root)
        child.poll()
    assert state['status'] == 'STOPPED' and child.poll() is not None
    if mode in ('observed', 'foreign-protected', 'unbound-survivor', 'known-moved'):
        args.observe_role = None
        result = module.audit_node(args, config)
        assert result['status'] == 'ZERO' and result['processes'] == []


@pytest.mark.parametrize('unbound,step,auditor_tag', [
    (False, '3', False), (True, '3', False), (True, 'batch', False),
    (True, 'extern', False), (True, None, False), (False, '3', True)])
def test_recovery_audit_distinguishes_original_job_from_auditor(
        node_container, monkeypatch, unbound, step, auditor_tag):
    """Real PID/start/namespace; control cgroup text and optionally remove binding tags."""
    config, container, frozen, _, _ = node_container
    module = importlib.import_module('_spec217_ops.allocation')
    args = _role_args(config, frozen, timeout=5)
    args.audit_node = config['nodes'][0]['id']
    args.observe_role = None
    args.audit_target_job = '12345'
    args.recovery_id = 'c' * 32
    monkeypatch.setenv('SLURM_JOB_ID', '23456')
    root = frozen.parent / 'recovery-fixture' / config['deployment_id']
    container.cluster._private_directory(root)
    state = dict(schema='ndnsf-di-host-operation-v1', deployment_id=config['deployment_id'],
                 boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
                 evidence_root=str(root), status='STARTING', launches=[])
    tag = module._audit_id(args.audit_node) if auditor_tag else 'p0'
    env = dict(os.environ, NDNSF_DEPLOYMENT_ACTOR_ID=tag,
               NDNSF_DEPLOYMENT_BOOT_ID=args.boot_id,
               NDNSF_DEPLOYMENT_CONFIG_SHA256=args.configuration_sha256)
    child, _ = container.cluster._spawn(state, root, tag, 'provider',
        [sys.executable, '-c', 'import time; time.sleep(60)'], env, lambda: None)
    original_read = Path.read_text

    def read_text(path, *argv, **kwargs):
        if str(path) == '/proc/self/cgroup':
            return '0::/slurm/job_23456/step_3\n'
        if str(path) == '/proc/' + str(child.pid) + '/cgroup':
            # Equal step numbers across different jobs must not hide a survivor.
            return '0::/slurm/job_12345' + ('/step_' + step if step else '') + '\n'
        return original_read(path, *argv, **kwargs)

    monkeypatch.setattr(Path, 'read_text', read_text)
    original_identity = module.process_identity

    def identity(pid):
        proof = original_identity(pid)
        if unbound and pid == child.pid and proof is not None:
            proof['bindings'] = {}
        return proof

    monkeypatch.setattr(module, 'process_identity', identity)
    try:
        result = module.audit_node(args, config)
        assert result['status'] == 'SURVIVORS'
        assert any(row['pid'] == child.pid for row in result['processes'])
        assert result['job_id'] == '12345' and result['auditor_job_id'] == '23456'
        assert result['recovery_id'] == args.recovery_id
    finally:
        container.cluster._close(state, root)
        child.poll()
    result = module.audit_node(args, config)
    assert result['status'] == 'ZERO' and result['processes'] == []
    assert result['errors'] == [] and result['job_id'] == '12345'
    assert (frozen.parent / 'nodes' / args.audit_node / 'host-audit-recovery.json').is_file()
    assert not (frozen.parent / 'nodes' / args.audit_node / 'host-audit-final.json').exists()


def test_installed_allocation_and_route_shell_dispatch_use_explicit_interpreter(node_container):
    _, container, _, _, _ = node_container
    installed_root = Path(container.__file__).parents[2]
    python = str(installed_root.parents[2] / 'bin/python3')
    for name in ('run-allocation-topology.sh', 'configure-allocation-routes.sh'):
        script = container.SCRIPTS / name
        command = ['/bin/bash', str(script), '--deployment', '/bound/input.json',
                   '--control-python', python, '--help']
        result = subprocess.run(command, env=dict(os.environ, PATH='/usr/bin:/bin',
                                PYTHONPATH='/poisoned/checkout'), capture_output=True, text=True, timeout=10)
        assert result.returncode == 0, result.stderr
        assert '--configuration-sha256' in result.stdout and '--audit-node' in result.stdout
        missing = subprocess.run(['/bin/bash', str(script), '--deployment', '/bound/input.json'],
                                 capture_output=True, text=True, timeout=10)
        assert missing.returncode == 2 and 'CONTROL_PYTHON_REQUIRED' in missing.stderr


@pytest.mark.parametrize('readback', ['valid', 'wrong-face', 'wrong-prefix',
                                    'eventual', 'always-missing', 'native-error'])
def test_inner_management_checks_native_route_readback(node_container, monkeypatch, readback):
    config, container, frozen, _, run = node_container
    node_module = importlib.import_module('_spec217_ops.node')
    remote = copy.deepcopy(config['nodes'][0])
    remote.update(id='remote', host='other-node')
    remote['nfd']['address'] = '192.0.2.2'
    config['nodes'].append(remote)
    config['network']['routes'] = [{'from': 'local', 'to': 'remote', 'prefix': '/test/group'}]
    assert run('--management', 'nfdc', '--node', 'local').returncode == 0
    args = _role_args(config, frozen, actor=None, management='nfdc')
    _role_environment(monkeypatch, args, 'nfdc.local')
    commands = []
    monkeypatch.setattr(node_module.shutil, 'which', lambda name: '/usr/bin/nfdc')

    route_reads = []

    def finite(state, root, argv, env, guard, **options):
        commands.append(argv[1:])
        if argv[1:] == ['strategy', 'list']:
            return 'prefix=/test/group strategy=/localhost/nfd/strategy/multicast\n'
        if argv[1:3] == ['face', 'list']:
            uri = 'udp4://192.0.2.2:6363' if readback != 'wrong-face' else 'udp4://192.0.2.3:6363'
            return 'faceid=257 remote=' + uri + ' local=udp4://192.0.2.1:6363\n'
        if argv[1:3] == ['route', 'show']:
            route_reads.append(argv)
            if readback == 'native-error':
                raise container.cluster.ClusterError('NATIVE_COMMAND_EXIT:7:/usr/bin/nfdc')
            if readback == 'always-missing' or readback == 'eventual' and len(route_reads) < 3:
                return 'Route not found\n'
            prefix = '/8=test/8=group' if readback != 'wrong-prefix' else '/test/other'
            return 'prefix=' + prefix + ' nexthop=257 origin=static cost=10\n'
        return ''

    monkeypatch.setattr(node_module, '_finite', finite)
    if readback == 'always-missing':
        monkeypatch.setattr(node_module.time, 'sleep', lambda seconds: None)
    result = node_module.run_role(args)
    if readback in ('valid', 'eventual'):
        assert result['execution'] == 'COMPLETE' and result['readiness'] == 'MANAGEMENT_VERIFIED'
        assert ['route', 'add', 'prefix', '/test/group', 'nexthop', 'udp4://192.0.2.2:6363', 'cost', '10'] in commands
        assert ['route', 'show', 'prefix', '/test/group'] in commands
        assert len(route_reads) == (3 if readback == 'eventual' else 1)
        assert sum(command[:2] == ['route', 'add'] for command in commands) == 1
    elif readback == 'always-missing':
        assert result['execution'] == 'FAILED' and 'READBACK_TIMEOUT' in result['failure']
        assert 1 < len(route_reads) <= 32
    elif readback == 'native-error':
        assert result['execution'] == 'FAILED' and 'NATIVE_COMMAND_EXIT:7' in result['failure']
        assert len(route_reads) == 1
    else:
        assert result['execution'] == 'FAILED' and 'READBACK_MISSING' in result['failure']
    assert result['status'] == 'STOPPED' and result['host_audit'] == 'UNKNOWN'


@pytest.mark.parametrize('case', ['verified', 'workstation-provider', 'ambiguous', 'wrong-local',
                                  'wrong-nexthop'])
def test_requester_edge_binds_only_unique_inbound_face(ops, monkeypatch, case):
    node_module = importlib.import_module('_spec217_ops.node')
    monkeypatch.setattr(node_module.time, 'sleep', lambda seconds: None)
    config = dict(requester_edge=dict(node='edge', peer_ipv4='192.0.2.9'),
                  network=dict(group='/test/group'),
                  actors=[dict(kind='requester', identity='/test/user')])
    if case == 'workstation-provider':
        config['actors'].extend([dict(kind='provider', identity='/test/text', external=True),
                                 dict(kind='provider', identity='/test/denoiser', external=False),
                                 dict(kind='repo', identity='/test/repo', external=True)])
    node = dict(id='edge', nfd=dict(address='192.0.2.5', port=6363))
    calls = []

    def run(argv, **options):
        calls.append(argv)
        if argv == ['face', 'list']:
            local = '59600' if case == 'wrong-local' else '6363'
            face = 'faceid=258 remote=tcp4://192.0.2.9:33223 local=tcp4://192.0.2.5:' + local + '\n'
            return face + (face.replace('258', '259').replace('33223', '33224')
                           if case == 'ambiguous' else '')
        if argv[:2] == ['route', 'add']:
            assert argv[-2:] == ['nexthop', '258']
            return ''
        assert argv[:3] == ['route', 'show', 'prefix'] and options['allow_route_not_found']
        return 'prefix=' + argv[-1] + ' nexthop=' + ('259' if case == 'wrong-nexthop' else '258')

    if case in ('verified', 'workstation-provider'):
        prefixes = ['/test/user', '/test/group']
        if case == 'workstation-provider':
            prefixes.extend(['/test/text', '/test/repo'])
        observed = node_module._bind_requester_edge(config, node, run, lambda: None)
        assert observed == dict(node='edge', face_id=258, remote='tcp4://192.0.2.9:33223',
                                local='tcp4://192.0.2.5:6363', prefixes=prefixes)
        for prefix in prefixes:
            assert calls.count(['route', 'show', 'prefix', prefix]) == 1
        assert calls.count(['route', 'show', 'prefix', '/test/group']) == 1
    else:
        expected = {'ambiguous': 'FACE_AMBIGUOUS', 'wrong-local': 'FACE_NOT_FOUND',
                    'wrong-nexthop': 'ROUTE_READBACK_MISSING'}
        with pytest.raises(node_module.cluster.ClusterError, match='REQUESTER_EDGE_' + expected[case]):
            node_module._bind_requester_edge(config, node, run, lambda: None)
        if case != 'wrong-nexthop':
            assert all(call == ['face', 'list'] for call in calls)


@pytest.mark.parametrize('code,message,allowed', [
    (6, 'Route not found', True), (6, 'RIB dataset failed', True),
    (7, 'Route not found', True), (6, 'Route not found', False), (0, 'ready', False)])
def test_native_management_only_tolerates_explicit_route_not_found(
        ops, tmp_path, code, message, allowed):
    """Exercise real owned subprocesses; all other native failures remain fatal."""
    node = importlib.import_module('_spec217_ops.node')
    state = dict(schema='ndnsf-di-host-operation-v1', deployment_id='management-test',
                 boot_id='b' * 32, configuration_sha256='c' * 64, launches=[])
    root = tmp_path / 'management'
    state['evidence_root'] = str(root)
    node.cluster._private_directory(root)
    environment = dict(os.environ, NDNSF_DEPLOYMENT_BOOT_ID=state['boot_id'],
                       NDNSF_DEPLOYMENT_CONFIG_SHA256=state['configuration_sha256'])
    argv = [sys.executable, '-c', 'import sys; print(sys.argv[1]); sys.exit(int(sys.argv[2]))',
            message, str(code)]
    try:
        if code == 0 or code == 6 and message == 'Route not found' and allowed:
            assert node._finite(state, root, argv, environment, lambda: None,
                                allow_route_not_found=allowed).strip() == message
        else:
            with pytest.raises(node.cluster.ClusterError, match='NATIVE_COMMAND_EXIT'):
                node._finite(state, root, argv, environment, lambda: None,
                             allow_route_not_found=allowed)
    finally:
        closed = node.cluster._close(state, root)
    assert closed['status'] == 'STOPPED'
    assert all(row['status'] == 'ZERO' and not row['forced'] for row in closed['cleanup'])


def test_tiger_submit_check_does_not_read_remote_credentials(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config = _tiger_config(root, config)
    path = write_config(root, config)
    assert parser.check_deployment(path)["platform"] == "slurm-apptainer"
    assert not Path("/remote/requester-private.pem").exists()
    config["platform"]["slurm"]["unknown"] = True
    with pytest.raises(parser.DeploymentConfigError, match="unknown fields"):
        parser.load_deployment(write_config(root, config))


_BENCHMARK_ERRORS = {
    'bench-no-restart': 'SLURM_RESULT_BENCHMARK_RESTART',
    'bench-forced': 'SLURM_RESULT_PROCESS_CLEANUP',
    'bench-reused': 'SLURM_RESULT_BENCHMARK_STEP_REUSED',
    'bench-no-original': 'SLURM_RESULT_BENCHMARK_PHASE_NOT_CLOSED',
    'bench-exit': 'SLURM_RESULT_BENCHMARK_PHASE_NOT_CLOSED',
    'bench-path': 'SLURM_RESULT_BENCHMARK_RECEIPT',
    'bench-reference': 'SLURM_RESULT_BENCHMARK_COMMAND',
    'bench-mismatch': 'SLURM_RESULT_BENCHMARK_RECEIPT',
    'bench-job': 'ALLOCATION_ROLE_RECEIPT_MISMATCH',
    'bench-incarnation': 'SLURM_RESULT_BENCHMARK_PHASES',
    'bench-owner': 'SLURM_RESULT_BENCHMARK_OWNER',
}


def _write_benchmark_steps(change, owner, write, args, config, allocation, role, receipt):
    plan = owner.benchmark_phases(config)
    latest = allocation.setdefault('benchmark_role_phases', {})
    rows = allocation.setdefault('benchmark_phases', [])
    if role['kind'] == 'repo':
        for index in range(1, 4):
            phase = 'incarnation-{}'.format(index)
            original = owner._receipt_path(args, role, phase_id=phase)
            current = dict(receipt, step_id=str(20 + index))
            if change == 'bench-reused' and index == 2:
                current['step_id'] = '21'
            if change != 'bench-no-original' or index != 1:
                write(original, current)
            latest[role['id']] = phase
        if change == 'bench-owner':
            latest[role['id']] = 'incarnation-1'
        receipt.update(current)
    if role['kind'] == 'requester':
        for index, item in enumerate(plan):
            phase = owner.benchmark_phase_id(item)
            path = Path(allocation['evidence_root']) / 'benchmark-phases' / (phase + '.json')
            row = dict(item, id=phase, receipt=str(path))
            if item['phase'] == 'write':
                row['repoRestarted'] = True
            current = copy.deepcopy(receipt)
            current['step_id'] = str(10 + index)
            reference = args.deployment.parent / 'actors' / role['id'] / 'benchmark-references'
            current['launches'][0]['argv'] = [
                str(Path(config['release']['prefix']) / 'bin/ndnsf-repo-file-benchmark'),
                '--phase', 'write' if item['phase'] == 'write' else 'read',
                '--reference', str(reference / 'round-{}.reference.json'.format(item['round']))]
            if index == 3:
                if change == 'bench-reference':
                    current['launches'][0]['argv'][-1] = 'wrong.reference.json'
                if change == 'bench-no-restart':
                    del row['repoRestarted']
                if change == 'bench-forced':
                    current['cleanup'][0]['forced'] = True
                if change == 'bench-exit':
                    current['exit_code'] = 7
                if change == 'bench-path':
                    row['receipt'] = str(path.with_name('redirect.json'))
                    write(Path(row['receipt']), dict(current, benchmark=item))
                if change == 'bench-job':
                    current['job_id'] = '456'
                if change == 'bench-incarnation':
                    row['repo_incarnation'] = 0
            write(owner._receipt_path(args, role, phase_id=phase), current)
            if change == 'bench-mismatch' and index == 3:
                current['step_id'] = '999'
            write(path, dict(current, benchmark=item))
            rows.append(row)
            latest[role['id']] = phase
        receipt.update(current)


@pytest.mark.parametrize('change', ['complete', 'missing-audit', 'foreign-audit', 'wrong-job',
                                  'forced', 'missing-role', 'failed-role', 'wrong-proof',
                                  'survivor', 'external', 'failed-request', 'partial-start',
                                  'identity-fail', 'not-spawned', 'pre-entry-fail',
                                  'false-exit', 'float-exit', 'float-pid',
                                  'early-native-exit', 'early-wrong-reason', 'early-foreign-boot',
                                  'early-foreign-config', 'early-foreign-release', 'early-foreign-job',
                                  'early-foreign-node', 'early-foreign-role', 'early-foreign-host',
                                  'early-foreign-cgroup',
                                  'early-audit-error', 'early-bad-scope', 'early-success-role',
                                  'early-zero-exit', 'early-bool-exit', 'early-float-exit',
                                  'early-none-exit', 'early-foreign-owner', 'early-open-role',
                                  'early-complete', 'early-forced', 'early-survivor',
                                  'early-missing-final', 'repo-startup-failure', 'repo-complete-missing',
                                  'service-window', 'service-window-foreign',
                                  'bench-ok', 'bench-scheduler', *_BENCHMARK_ERRORS])
def test_slurm_snapshot_consumes_bound_closeout_without_runtime_inputs(node_container, monkeypatch, change):
    """Receipt admission only: no assertion about synthetic native inference results."""
    config, container, frozen, _, run = node_container
    if change == 'external':
        next(actor for actor in config['actors'] if actor['kind'] == 'controller')['external'] = True
    assert run('--actor', 'p0').returncode == 0
    if change.startswith('service-window'):
        next(actor for actor in config['actors'] if actor['kind'] == 'requester')['external'] = True
        config['service_window_seconds'] = 10
        container.cluster.write_json(frozen, config)
    if change.startswith('bench-'):
        next(a for a in config['actors'] if a['kind'] == 'repo').update(id='storage')
        next(a for a in config['actors'] if a['kind'] == 'requester').update(id='bench-user')
    if change.startswith(('repo-', 'bench-')):
        config['operation'] = 'repo-benchmark'
        config['repo_benchmark'] = {'repetitions': 3}
        container.cluster.write_json(frozen, config)
    owner = importlib.import_module('_spec217_ops.allocation')
    backend = importlib.import_module('_spec217_ops.slurm')
    args = _role_args(config, frozen)
    root = frozen.parent
    boot, digest = args.boot_id, args.configuration_sha256
    reference = dict(boot_id=boot, configuration_sha256=digest,
                     release_sha256=args.release_sha256, job_id='12345')
    state = dict(schema=backend.SCHEMA, deployment_id=config['deployment_id'], boot_id=boot,
                 configuration_sha256=digest, evidence_root=str(root), status='AWAITING_NODE_AUDIT',
                 job_reference=reference, failure=None, needs_closeout=True, launches=[])
    scheduler = dict(reference=reference, terminal=True, status='TERMINAL',
                     state='COMPLETED', exit_code='0:0')
    if change == 'bench-scheduler':
        scheduler.update(state='FAILED', exit_code='1:0')
    class Adapter:
        def deployment_status(self, ref, **kwargs):
            assert ref == reference
            return copy.deepcopy(scheduler)

        cancel_deployment = deployment_status

    monkeypatch.setattr(backend, 'SlurmApptainerAdapter', Adapter)
    monkeypatch.delenv('SLURM_JOB_ID', raising=False)
    roles = owner._roles(config)
    binding = dict(boot_id=boot, configuration_sha256=digest,
                   release_sha256=args.release_sha256, job_id='12345')

    def groups(tag):
        env = dict(NDNSF_DEPLOYMENT_ACTOR_ID=tag, NDNSF_DEPLOYMENT_BOOT_ID=boot,
                   NDNSF_DEPLOYMENT_CONFIG_SHA256=digest)
        proof = dict(pid=321, pgid=321, uid=os.getuid(), start_ticks=123, exe='/controlled/native',
                     bindings=env)
        return dict(launches=[dict(id=tag, bindings=env, proof=proof)],
                    cleanup=[dict(id=tag, status='ZERO', forced=False)])

    allocation = dict(binding, **groups('controlled-srun'), schema='ndnsf-di-host-operation-v1',
        deployment_id=config['deployment_id'], evidence_root=str(root / 'supervisor' / config['deployment_id']),
        status='STOPPED', execution='COMPLETE', readiness='SERVICES_READY', failure=None,
        roles=roles, external_references=[])
    partial = change in ('partial-start', 'identity-fail', 'not-spawned', 'pre-entry-fail',
                         'repo-startup-failure')
    if partial:
        roles = [role for role in roles if role['kind'] in ('nfd', 'nfdc', 'controller')]
        allocation.update(roles=roles, execution='FAILED', failure='controlled startup failure')
    if change in ('not-spawned', 'pre-entry-fail'):
        tag = container.management_role_id('step', 'controller')
        attempt = groups(tag)
        if change == 'not-spawned':
            attempt['launches'][0].pop('proof')
            attempt['launches'][0]['spawn_failed'] = True
        allocation['launches'] += attempt['launches']
        allocation['cleanup'] += attempt['cleanup']
    for role in roles:
        receipt = dict(binding, **groups(role['id']), schema='ndnsf-di-node-role-v1',
            role_id=role['id'], role_kind=role['kind'], node_id=role['node'], step_id='3',
            cleanup_scope='PID_NAMESPACE', status='STOPPED', failure=None, exit_code=0,
            execution='COMPLETE' if role['kind'] in ('requester', 'nfdc') else 'SERVICE_STOPPED',
            pid_namespace='pid:[controlled]')
        if role['kind'] == 'controller' and partial:
            receipt.update(execution='FAILED', failure='controlled startup failure')
            if change == 'identity-fail':
                receipt.update(groups('management-0'))
        if role['id'] == 'p0':
            if change == 'forced':
                receipt['cleanup'][0]['forced'] = True
            if change == 'failed-role':
                receipt.update(execution='FAILED', failure='controlled native exit')
        if role['kind'] == 'requester' and change == 'failed-request':
            receipt.update(execution='FAILED', failure='native requester exit7', exit_code=7)
            allocation.update(execution='FAILED', failure='native requester exit7')
        if role['kind'] == 'requester' and change.startswith('early-'):
            if change != 'early-complete':
                allocation.update(execution='FAILED', failure='native requester exited before observation')
            if change not in ('early-success-role', 'early-complete'):
                receipt.update(execution='FAILED', failure='native requester exit1', exit_code=1)
            if change in ('early-zero-exit', 'early-bool-exit', 'early-float-exit', 'early-none-exit'):
                receipt['exit_code'] = {'early-zero-exit': 0, 'early-bool-exit': True,
                                        'early-float-exit': 1.0, 'early-none-exit': None}[change]
            if change == 'early-foreign-owner':
                receipt['launches'][0]['proof']['uid'] = os.getuid() + 1
            if change == 'early-open-role':
                receipt['status'] = 'RUNNING'
            if change == 'early-forced':
                receipt['cleanup'][0]['forced'] = True
        if role['kind'] == 'requester' and change in ('false-exit', 'float-exit'):
            receipt['exit_code'] = False if change == 'false-exit' else 0.0
        if role['id'] == 'p0' and change == 'float-pid':
            receipt['launches'][0]['proof']['pid'] = 321.0
        if not ((change == 'missing-role' and role['id'] == 'p0') or
                (change in ('not-spawned', 'pre-entry-fail') and role['kind'] == 'controller')):
            container.cluster.write_json(owner._receipt_path(args, role), receipt)
        if change.startswith('bench-'):
            _write_benchmark_steps(change, owner, container.cluster.write_json, args, config,
                                   allocation, role, receipt)
        proof = dict(receipt['launches'][0]['proof'], nspid=[321],
                     pid_namespace=receipt['pid_namespace'], cgroup='0::/slurm/job_12345/step_' + receipt['step_id'])
        observed = dict(binding, schema='ndnsf-di-host-node-audit-v1', node_id=role['node'],
                        role_id=role['id'], status='OBSERVED', native_process=proof)
        if role['kind'] == 'requester' and change.startswith('early-'):
            observed = dict(binding, schema='ndnsf-di-host-node-audit-v1', node_id=role['node'],
                            host=config['nodes'][0]['host'], status='UNKNOWN', errors=[],
                            cleanup_scope='HOST_UID_JOB',
                            auditor_cgroup='0::/slurm/job_12345/step_9',
                            failure='ALLOCATION_NATIVE_HOST_PID_NOT_OBSERVED:' + role['id'])
            fields = {'early-foreign-boot': 'boot_id', 'early-foreign-config': 'configuration_sha256',
                      'early-foreign-release': 'release_sha256', 'early-foreign-job': 'job_id',
                      'early-foreign-node': 'node_id', 'early-foreign-role': 'role_id',
                      'early-foreign-host': 'host'}
            if change in fields:
                observed[fields[change]] = 'foreign'
            if change == 'early-foreign-cgroup':
                observed['auditor_cgroup'] = '0::/slurm/job_999/step_9'
            if change == 'early-wrong-reason':
                observed['failure'] = 'ALLOCATION_NATIVE_HOST_PID_NOT_OBSERVED:another-role'
            if change == 'early-audit-error':
                observed['errors'] = ['unreadable process']
            if change == 'early-bad-scope':
                observed['cleanup_scope'] = 'PID_NAMESPACE'
        if role['id'] == 'p0' and change == 'wrong-proof':
            observed['native_process']['start_ticks'] += 1
        if not (partial and role['kind'] == 'controller'):
            container.cluster.write_json(root / 'nodes' / role['node'] /
                                          ('host-audit-' + role['id'] + '.json'), observed)
    for node in config['nodes']:
        audit = dict(binding, schema='ndnsf-di-host-node-audit-v1', node_id=node['id'],
                     host=node['host'], status='ZERO', cleanup_scope='HOST_UID_JOB', processes=[], errors=[])
        if change == 'foreign-audit':
            audit['boot_id'] = 'foreign'
        if change in ('survivor', 'early-survivor'):
            audit['processes'] = [{'pid': 999}]
        if change not in ('missing-audit', 'early-missing-final'):
            container.cluster.write_json(root / 'nodes' / node['id'] / 'host-audit-final.json', audit)
    if change == 'wrong-job':
        allocation['job_id'] = '999'
    if change == 'external' or change.startswith('service-window'):
        allocation['external_references'] = [dict(id=actor['id'], kind=actor['kind'], verification='NOT_PROBED')
                                             for actor in config['actors'] if actor['external']]
    if change.startswith('service-window'):
        window = dict(binding, seconds=10, ready_at=1.0)
        allocation.update(service_window=window, readiness='OWNED_SERVICES_READY')
        published = dict(window, boot_id='foreign') if change.endswith('foreign') else window
        container.cluster.write_json(root / 'service-window.json', published)
    container.cluster.write_json(root / 'allocation.json', allocation)
    # Status/down must not re-admit missing model, release or image runtime inputs.
    Path(config['platform']['sif']).unlink()
    Path(config['release']['manifest']).unlink()
    result = backend.snapshot(state, timeout=2)
    assert result['oracle'] == 'NOT_RUN'
    if change in ('bench-ok', 'bench-scheduler'):
        assert result['status'] == ('COMPLETE' if change == 'bench-ok' else 'FAILED'), result
        assert (result['execution'] == 'REPO_BENCHMARK_COMPLETE') == (change == 'bench-ok')
        assert result['actor_cleanup'] == 'ZERO'
    elif change == 'service-window':
        assert result['status'] == 'EXTERNAL_UNVERIFIED' and result['actor_cleanup'] == 'ZERO'
        assert result['requester'] == dict(completion='EXTERNAL_UNVERIFIED', exit_code=None)
    elif change in ('complete', 'external', 'failed-request', 'early-native-exit') or partial:
        expected = ('FAILED' if partial else
                    {'complete': 'COMPLETE', 'external': 'EXTERNAL_UNVERIFIED',
                     'failed-request': 'FAILED', 'early-native-exit': 'FAILED'}[change])
        assert result['status'] == expected and result['actor_cleanup'] == 'ZERO'
        assert result['requester']['exit_code'] == (
            None if partial else 7 if change == 'failed-request' else 1 if change == 'early-native-exit' else 0)
        if partial:
            assert result['requester']['completion'] == 'NOT_STARTED'
    else:
        assert result['status'] == 'UNKNOWN' and result['actor_cleanup'] == 'UNVERIFIED'
        assert result.get('allocation_error')
        if change in _BENCHMARK_ERRORS:
            assert result['allocation_error'].startswith(_BENCHMARK_ERRORS[change]), result
            assert result['execution'] != 'REPO_BENCHMARK_COMPLETE'
    operation = root / 'operation' / config['deployment_id']
    container.cluster._private_directory(operation)
    container.cluster.write_json(operation / 'state.json', state)
    closed = backend.run_slurm('down', frozen, operation, timeout=2)
    persisted = json.loads((operation / 'state.json').read_text())
    assert (persisted['status'] == 'STOPPED') == (result['actor_cleanup'] == 'ZERO')
    assert persisted['needs_closeout'] == (result['actor_cleanup'] != 'ZERO')
    assert closed['status'] == result['status']


@pytest.mark.parametrize('change', ['none', 'boot', 'config', 'release', 'job', 'node', 'host',
                                  'auditor-job', 'auditor-cgroup', 'recovery-id', 'survivor',
                                  'unreadable', 'missing-owner', 'wrong-owner-boot',
                                  'forced-owner', 'live',
                                  'existing-allocation', 'allocation-symlink', 'auditor-step',
                                  'missing-step', 'failed-owner', 'missing-exit', 'bool-exit',
                                  'null-cgroup', 'numeric-cgroup', 'failed-allocation',
                                  'failed-wrong-job', 'failed-complete', 'failed-no-reason',
                                  'failed-complete-no-reason', 'failed-complete-wrong-job',
                                  'failed-complete-tampered',
                                  'failed-tampered', 'failed-disappeared', 'failed-stopped',
                                  'failed-running', 'failed-stopped-complete',
                                  'failed-stopped-no-reason', 'interrupted-allocation',
                                  'interrupted-stopped', 'interrupted-wrong-job',
                                  'interrupted-no-reason'])
def test_missing_allocation_requires_independent_bound_recovery(node_container, monkeypatch, change):
    """Admission fixtures only; runtime recovery is checked separately on Tiger."""
    config, container, frozen, _, _ = node_container
    container.cluster.write_json(frozen, config)
    backend = importlib.import_module('_spec217_ops.slurm')
    owner = importlib.import_module('_spec217_ops.allocation')
    args = _role_args(config, frozen)
    evidence, nonce = frozen.parent, 'c' * 32
    reference = dict(boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
                     release_sha256=args.release_sha256, job_id='12345')
    state = dict(schema=backend.SCHEMA, deployment_id=config['deployment_id'],
                 boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
                 evidence_root=str(evidence), status='AWAITING_NODE_AUDIT',
                 job_reference=reference, failure='EDQUOT', needs_closeout=True,
                 launches=[], recovery_id=nonce)
    scheduler = dict(reference=reference, terminal=True, status='TERMINAL',
                     state='FAILED', exit_code='1:0', live_verified=False)
    if change == 'live':
        scheduler.update(terminal=False, status='RUNNING', state='RUNNING', live_verified=True)

    class Adapter:
        def deployment_status(self, ref, **kwargs):
            assert ref == reference
            return copy.deepcopy(scheduler)

        cancel_deployment = deployment_status

    monkeypatch.setattr(backend, 'SlurmApptainerAdapter', Adapter)
    node = config['nodes'][0]
    tag = owner._audit_id(node['id'])
    bindings = dict(NDNSF_DEPLOYMENT_ACTOR_ID=tag,
                    NDNSF_DEPLOYMENT_BOOT_ID=args.boot_id,
                    NDNSF_DEPLOYMENT_CONFIG_SHA256=args.configuration_sha256)
    audit_root = evidence / 'recovery' / nonce / node['id'] / config['deployment_id']
    container.cluster._private_directory(audit_root)
    audit_state = dict(schema='ndnsf-di-host-operation-v1', deployment_id=config['deployment_id'],
        boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
        evidence_root=str(audit_root), recovery_id=nonce, status='STOPPED', audit_exit_code=0,
        launches=[dict(id=tag, bindings=bindings, proof=dict(pid=321, pgid=321,
            uid=os.getuid(), start_ticks=123, bindings=bindings))],
        cleanup=[dict(id=tag, status='ZERO', forced=change == 'forced-owner')])
    if change != 'missing-owner':
        if change == 'failed-owner':
            audit_state['audit_exit_code'] = 9
        elif change == 'missing-exit':
            audit_state.pop('audit_exit_code')
        elif change == 'bool-exit':
            audit_state['audit_exit_code'] = False
        elif change == 'wrong-owner-boot':
            audit_state['boot_id'] = 'f' * 32
        container.cluster.write_json(audit_root / 'state.json', audit_state)
    audit = dict(schema='ndnsf-di-host-node-audit-v1', node_id=node['id'], host=node['host'],
        boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
        release_sha256=args.release_sha256, job_id='12345', auditor_job_id='23456',
        recovery_id=nonce, auditor_cgroup='0::/slurm/job_23456/step_0\n', auditor_step_id='0',
        status='ZERO', cleanup_scope='HOST_UID_JOB', processes=[], errors=[])
    fields = {'boot': 'boot_id', 'config': 'configuration_sha256', 'release': 'release_sha256',
              'job': 'job_id', 'node': 'node_id', 'host': 'host', 'auditor-job': 'auditor_job_id',
              'auditor-cgroup': 'auditor_cgroup', 'recovery-id': 'recovery_id',
              'auditor-step': 'auditor_step_id'}
    if change in fields:
        audit[fields[change]] = 'foreign'
    if change == 'survivor':
        audit.update(status='SURVIVORS', processes=[dict(pid=999)])
    if change == 'unreadable':
        audit.update(status='UNKNOWN', errors=['UNREADABLE:999'])
    if change == 'missing-step':
        audit.pop('auditor_step_id')
    if change in ('null-cgroup', 'numeric-cgroup'):
        audit['auditor_cgroup'] = None if change == 'null-cgroup' else 7
    target = evidence / 'nodes' / node['id'] / 'host-audit-recovery.json'
    container.cluster.write_json(target, audit)
    if change == 'existing-allocation':
        container.cluster.write_json(evidence / 'allocation.json', {})
    if change == 'allocation-symlink':
        (evidence / 'allocation.json').symlink_to(evidence / 'absent')
    if change.startswith(('failed-', 'interrupted-')):
        allocation = dict(schema='ndnsf-di-host-operation-v1', deployment_id=config['deployment_id'],
            boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
            release_sha256=args.release_sha256, job_id='12345',
            evidence_root=str(evidence / 'supervisor' / config['deployment_id']),
            status='UNKNOWN', execution='FAILED', failure='ALLOCATION_STEP_EXIT:route-config:1')
        if change.startswith('interrupted-'):
            allocation.update(execution='INTERRUPTED', failure='ALLOCATION_SIGTERM')
        if change in ('failed-wrong-job', 'interrupted-wrong-job', 'failed-complete-wrong-job'):
            allocation['job_id'] = '999'
        if change.startswith('failed-complete'):
            allocation.update(execution='COMPLETE', failure='ALLOCATION_FINAL_AUDIT_EXIT:node-1')
        if change in ('failed-no-reason', 'interrupted-no-reason', 'failed-complete-no-reason'):
            allocation['failure'] = ''
        target = evidence / 'allocation.json'
        container.cluster.write_json(target, allocation)
        original = target.read_bytes()
        state['recovery_allocation_sha256'] = hashlib.sha256(original).hexdigest()
        if change in ('failed-tampered', 'failed-complete-tampered'):
            allocation['failure'] += ':changed'
            container.cluster.write_json(target, allocation)
        if change == 'failed-disappeared':
            target.unlink()
        if (change.startswith('failed-stopped') or
                change in ('failed-running', 'interrupted-stopped')):
            allocation['status'] = 'RUNNING' if change == 'failed-running' else 'STOPPED'
            if change == 'failed-stopped-complete':
                allocation.update(execution='COMPLETE', failure='ALLOCATION_FINAL_AUDIT_EXIT:node-1')
            if change == 'failed-stopped-no-reason':
                allocation['failure'] = ''
            container.cluster.write_json(target, allocation)
            original = target.read_bytes()
            state['recovery_allocation_sha256'] = hashlib.sha256(original).hexdigest()
    result = backend.snapshot(state, timeout=2)
    accepted = ('none', 'failed-allocation', 'failed-stopped', 'failed-complete',
                'failed-stopped-complete',
                'interrupted-allocation', 'interrupted-stopped')
    if change in accepted:
        expected_execution = 'INTERRUPTED' if change.startswith('interrupted-') else 'FAILED'
        assert result['actor_cleanup'] == 'ZERO' and result['status'] == expected_execution, result
        assert result['execution'] == expected_execution
        assert result['failure'] == ('EDQUOT' if change == 'none' else allocation['failure'])
        assert result['oracle'] == 'NOT_RUN' and result['readiness'] == 'UNVERIFIED'
    else:
        assert result['actor_cleanup'] == 'UNVERIFIED' and result['status'] == 'UNKNOWN'
    assert (not (evidence / 'allocation.json').exists() or change == 'existing-allocation' or
            change.startswith(('failed-', 'interrupted-')))
    if change in accepted and change != 'none':
        assert (evidence / 'allocation.json').read_bytes() == original


@pytest.mark.parametrize('outcome', ['zero', 'exit', 'stale', 'late-exit'])
@pytest.mark.parametrize('failed_allocation', [None, 'UNKNOWN', 'STOPPED'])
def test_down_runs_owned_audit_for_missing_allocation(node_container, monkeypatch, outcome,
                                                     failed_allocation):
    """Real bounded child ownership, with fixture audit replies rather than Slurm."""
    config, container, frozen, _, _ = node_container
    container.cluster.write_json(frozen, config)
    backend = importlib.import_module('_spec217_ops.slurm')
    args = _role_args(config, frozen)
    reference = dict(boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
                     release_sha256=args.release_sha256, job_id='12345')
    state = dict(schema=backend.SCHEMA, deployment_id=config['deployment_id'],
        boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
        evidence_root=str(frozen.parent), status='AWAITING_NODE_AUDIT',
        job_reference=reference, failure='EDQUOT', needs_closeout=True, launches=[])
    scheduler = dict(reference=reference, terminal=True, status='TERMINAL',
                     state='FAILED', exit_code='1:0', live_verified=False)
    original = None
    if failed_allocation:
        allocation = dict(schema='ndnsf-di-host-operation-v1', deployment_id=config['deployment_id'],
            boot_id=args.boot_id, configuration_sha256=args.configuration_sha256,
            release_sha256=args.release_sha256, job_id='12345',
            evidence_root=str(frozen.parent / 'supervisor' / config['deployment_id']),
            status=failed_allocation, execution='FAILED', failure='EDQUOT')
        container.cluster.write_json(frozen.parent / 'allocation.json', allocation)
        original = (frozen.parent / 'allocation.json').read_bytes()

    class Adapter:
        def deployment_status(self, ref, **kwargs):
            assert ref == reference
            return copy.deepcopy(scheduler)

        cancel_deployment = deployment_status

    monkeypatch.setattr(backend, 'SlurmApptainerAdapter', Adapter)
    monkeypatch.setattr(backend.shutil, 'which', lambda name: sys.executable)
    real_spawn = container.cluster._spawn
    commands, children = [], []
    reply = '''import json,sys,time
from pathlib import Path
argv=sys.argv[1:]
get=lambda key:argv[argv.index(key)+1]
time.sleep(0.15)
if OUTCOME == 'exit': raise SystemExit(9)
root=Path(get('--deployment')).parent
config=json.loads((root/'configuration.json').read_text())
node=next(n for n in config['nodes'] if n['id']==get('--audit-node'))
value=dict(schema='ndnsf-di-host-node-audit-v1',node_id=node['id'],host=node['host'],
    boot_id=get('--boot-id'),configuration_sha256=get('--configuration-sha256'),
    release_sha256=get('--release-sha256'),job_id=get('--audit-target-job'),
    auditor_job_id='23456',auditor_cgroup='0::/slurm/job_23456/step_0\\n',
    auditor_step_id='0',recovery_id=get('--recovery-id') if OUTCOME!='stale' else 'd'*32,
    status='ZERO',cleanup_scope='HOST_UID_JOB',processes=[],errors=[])
path=root/'nodes'/node['id']/'host-audit-recovery.json'
path.write_text(json.dumps(value));path.chmod(0o600)
if OUTCOME == 'late-exit': raise SystemExit(9)
'''.replace('OUTCOME', repr(outcome))

    def spawn(owner, root, tag, kind, argv, env, guard):
        assert kind == 'audit'
        nonce = argv[argv.index('--recovery-id') + 1]
        assert nonce != args.boot_id
        assert owner['boot_id'] == env['NDNSF_DEPLOYMENT_BOOT_ID'] == nonce
        assert argv[argv.index('--boot-id') + 1] == args.boot_id
        commands.append(list(argv))
        child, row = real_spawn(owner, root, tag, kind,
            [sys.executable, '-c', reply, *argv[1:]], env, guard)
        children.append(child)
        return child, row

    monkeypatch.setattr(container.cluster, '_spawn', spawn)
    operation = frozen.parent / 'manager' / config['deployment_id']
    container.cluster._private_directory(operation)
    container.cluster.write_json(operation / 'state.json', state)
    result = backend.run_slurm('down', frozen, operation, timeout=5)
    persisted = json.loads((operation / 'state.json').read_text())
    assert len(commands) == len(config['nodes']) == 1
    assert '--gres=none' in commands[0]
    assert commands[0][commands[0].index('--audit-target-job') + 1] == '12345'
    assert children and all(child.poll() is not None for child in children)
    if failed_allocation:
        assert (frozen.parent / 'allocation.json').read_bytes() == original
    else:
        assert not (frozen.parent / 'allocation.json').exists()
    if outcome == 'zero':
        assert result['operation_stage'] == persisted['status'] == 'STOPPED', result
        assert result['status'] == 'FAILED' and result['actor_cleanup'] == 'ZERO'
        assert result['failure'] == 'EDQUOT' and result['oracle'] == 'NOT_RUN'
        assert persisted['needs_closeout'] is False
    else:
        assert result['status'] == 'UNKNOWN' and result['actor_cleanup'] == 'UNVERIFIED'
        assert persisted['needs_closeout'] is True


@pytest.mark.parametrize('lost_submit_reply', [False, True])
@pytest.mark.parametrize('timing', (False, True))
@pytest.mark.parametrize('action', ('up', 'prepare'))
def test_installed_slurm_caller_persists_intent_and_never_resubmits(
        ops, deployment, monkeypatch, lost_submit_reply, timing, action):
    parser, cli = ops
    root, config = deployment
    config = _tiger_config(root, config)
    for key in config['storage'].keys() - {'max_bytes'}:
        config['storage'][key] = str(root / key)
    path = write_config(root, config)
    package = parser.__package__
    manager = importlib.import_module(package + '.cluster')
    backend = importlib.import_module(package + '.slurm')
    adapter_type = backend.SlurmApptainerAdapter
    operation = root / 'state_root' / config['deployment_id']
    state_path = operation / 'state.json'
    calls = []
    timeouts = []
    def runner(command, **options):
        calls.append(command)
        timeouts.append(options['timeout'])
        state = json.loads(state_path.read_text())
        reference = state['job_reference']
        if command[0] == 'sbatch':
            assert state['status'] == 'SUBMITTING' and reference['job_id'] is None
            if action == 'prepare':
                frozen = json.loads((Path(state['evidence_root']) / 'configuration.json').read_text())
                assert frozen['operation'] == 'prepare'
                assert frozen['platform']['slurm']['gpu']['count'] == 0
                assert not any(actor['kind'] == 'provider' for actor in frozen['actors'])
            assert hashlib.sha256(options['input'].encode()).hexdigest() == reference['script_sha256']
            assert '--deployment' in options['input']
            assert ('--timing' in options['input']) is timing
            assert state['runtime_timing'] is timing
            if lost_submit_reply:
                raise subprocess.TimeoutExpired(command, options['timeout'])
            output = '42\n'
        elif command[0] == 'squeue':
            output = ''
        elif command[0] == 'sacct':
            comment = adapter_type._deployment_comment(reference)
            submitted = time.strftime('%Y-%m-%dT%H:%M:%S', time.localtime())
            output = (f'42|{os.getuid()}|{comment}|COMPLETED|0:0|node-a|'
                      f'{reference["job_name"]}|{submitted}\n')
        else:
            raise AssertionError('unexpected scheduler side effect: ' + str(command))
        return subprocess.CompletedProcess(command, 0, stdout=output, stderr='')
    monkeypatch.setattr(backend, 'SlurmApptainerAdapter', lambda: adapter_type(runner=runner))
    first = manager.run_cluster(action, path, timeout=5, timing=timing)
    assert first['status'] == 'UNKNOWN'  # Scheduler completion cannot prove node cleanup/native success.
    assert first['job_reference']['job_id'] == '42'
    state = json.loads(state_path.read_text())
    boot = state['boot_id']
    assert state['needs_closeout']
    first_count = len(calls)
    repeated = manager.run_cluster(action, path, timeout=0.25)
    assert repeated['boot_id'] == boot and repeated['status'] == 'UNKNOWN'
    assert all(0 < value <= 0.25 for value in timeouts[first_count:])
    assert cli.main(['cluster', action, '--config', str(path), '--timeout', '5']) == 1
    assert sum(command[0] == 'sbatch' for command in calls) == 1
    # Public status/down locate the persisted reference even after model/image inputs vanish.
    (root / 'candidate.sif').unlink()
    inspected = manager.run_cluster('status', path, timeout=5)
    closed = manager.run_cluster('down', path, timeout=5)
    assert inspected['boot_id'] == closed['boot_id'] == boot
    assert closed['status'] == 'UNKNOWN' and closed['actor_cleanup'] == 'UNVERIFIED'
    assert not any(command[0] == 'scancel' for command in calls)


def test_slurm_quota_failure_after_submission_still_closes_the_same_job(
        ops, deployment, monkeypatch):
    parser, _ = ops
    root, config = deployment
    config = _tiger_config(root, config)
    for key in config['storage'].keys() - {'max_bytes'}:
        config['storage'][key] = str(root / key)
    path = write_config(root, config)
    package = parser.__package__
    manager = importlib.import_module(package + '.cluster')
    backend = importlib.import_module(package + '.slurm')
    save = backend._save
    submitted = []
    cancelled = []
    operation = root / 'state_root' / config['deployment_id']

    class Adapter:
        def prepare_deployment(self, config, script, *, boot_id, release_sha256):
            return dict(boot_id=boot_id, job_id=None,
                        configuration_sha256=hashlib.sha256(
                            json.dumps(config, sort_keys=True, separators=(',', ':')).encode()
                        ).hexdigest())

        def submit_deployment(self, config, reference, *, timeout):
            state = json.loads((operation/'state.json').read_bytes())
            assert state['status'] == 'SUBMITTING' and state['job_reference'] == reference
            identity = dict(reference, job_id='42')
            submitted.append(identity)
            return identity

        def cancel_deployment(self, reference, *, timeout):
            assert reference == submitted[0]
            cancelled.append(reference)
            return self.deployment_status(reference, timeout=timeout)

        def deployment_status(self, reference, *, timeout):
            assert reference['boot_id'] == submitted[0]['boot_id']
            assert reference['job_id'] in (None, submitted[0]['job_id'])
            return dict(reference=submitted[0], terminal=bool(cancelled),
                        never_allocated=bool(cancelled), live_verified=not cancelled,
                        state='CANCELLED' if cancelled else 'PENDING')

    def save_with_quota(operation_root, state):
        if submitted:
            raise OSError(errno.EDQUOT, 'controlled state filesystem quota')
        save(operation_root, state)

    monkeypatch.setattr(backend, 'SlurmApptainerAdapter', Adapter)
    monkeypatch.setattr(backend, '_save', save_with_quota)
    result = manager.run_cluster('up', path, timeout=5)
    assert result['status'] == 'STOPPED' and result['actor_cleanup'] == 'ZERO'
    assert result['job_reference'] == submitted[0]
    assert 'controlled state filesystem quota' in result['failure']
    assert cancelled == submitted
    state = json.loads((operation/'state.json').read_bytes())
    assert state['status'] == 'SUBMITTING' and state['boot_id'] == submitted[0]['boot_id']
    repeated = manager.run_cluster('up', path, timeout=1)
    assert repeated['job_reference'] == submitted[0]
    assert len(submitted) == 1


@pytest.mark.parametrize("change, message", [
    (lambda c: c.update(unknown=True), "unknown fields"),
    (lambda c: c["actors"].append(copy.deepcopy(c["actors"][-1])), "duplicate actor"),
    (lambda c: c["actors"][-1].update(identity="/8=test/8=p0"), "canonical NDN identity"),
    (lambda c: c["actors"][-1].update(node="absent"), "unknown node"),
    (lambda c: c["nodes"][0].update(host="other-host"), "one local node"),
    (lambda c: c["nodes"][0].update(cpus=1), "CPU overcommit"),
    (lambda c: c["nodes"][0].update(cpus=True), "expected integer"),
    (lambda c: c["actors"][-1]["resources"].update(gpu_devices=["2"]), "unavailable node device"),
    (lambda c: c["storage"].update(scratch_root="cache_root/scratch"), "disjoint"),
    (lambda c: c["requester"].update(core={"requester_identity": "/wrong/requester"}), "conflicts"),
    (lambda c: c["security"].update(controller_certificate="missing.cert"), "unavailable"),
    (lambda c: c["actors"][-1].update(parameters={"provider": "/wrong"}), "unknown fields"),
    (lambda c: c["actors"][-1].update(parameters={"workers": 0}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"repo-fetch-timeout-ms": 0}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"repo-fetch-timeout-ms": -1}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"repo-fetch-timeout-ms": True}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"repo-fetch-timeout-ms": 2147483648}), "native signed int"),
    (lambda c: c["actors"][-1].update(parameters={"assembly-timeout-ms": 0}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"artifact-cache-entries": 0}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"artifact-cache-entries": True}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"artifact-cache-entries": 2147483648}), "native signed int entry"),
    (lambda c: c["actors"][-1].update(parameters={"runner-cache-entries": -1}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"runner-cache-entries": True}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"runner-cache-entries": 2147483648}), "native signed int entry"),
    (lambda c: c["actors"][-1].update(parameters={"artifact-cache-max-mib": 0}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"artifact-cache-max-mib": True}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"artifact-cache-max-mib": -1}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"artifact-cache-max-mib": 2147483648}), "native signed int MiB"),
    (lambda c: c["actors"][-1].update(parameters={"exact-packet-disk-mib": 0}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"exact-packet-disk-mib": 131073}), "native disk ceiling"),
    (lambda c: c["actors"][-1].update(parameters={"tensor-segment-bytes": True}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"tensor-segment-bytes": 8801}), "native NDN packet ceiling"),
    (lambda c: c["actors"][-1].update(parameters={"assembly-timeout-ms": True}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"assembly-timeout-ms": 3600001}), "native assembly limit"),
    (lambda c: c["actors"][-1].update(parameters={"conversation-retention-ms": 0}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"conversation-retention-ms": -1}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"conversation-retention-ms": True}), "expected integer"),
    (lambda c: c["actors"][-1].update(parameters={"conversation-retention-ms": 3600001}), "native retention limit"),
    (lambda c: c["requester"]["grant"].update(content_key_file="key.pem"), "issuer private inputs"),
    (lambda c: c["artifact_authority"]["authority"].update(protection_epoch="other"), "conflicts"),
    (lambda c: c["requester"]["turns"][0].update(output_file="key.pem"), "overlaps protected input"),
    (lambda c: c["requester"]["turns"][0].update(checkpoint_output_file="input.bin"), "overlaps protected input"),
    (lambda c: c["requester"].update(statistics_file="credentials/requester/pib.db"), "overlaps installed runtime or credentials"),
    (lambda c: c["requester"].update(repository={"path": "."}), "overlaps protected input"),
    (lambda c: c["requester"].update(request={"provider_names": ["/unknown/provider"]}), "undeclared Provider"),
    (lambda c: c["requester"].update(fixed_placement={"role_providers": {"stage-0": "/unknown/provider"}}), "undeclared Provider"),
    (lambda c: c["requester"].update(test_stream_barrier={"ready_file": "ready"}), "experiment harness field"),
    (lambda c: c["requester"]["turns"][0].update(output_file="credentials"), "regular file path"),
])
def test_invalid_configuration_is_rejected_without_mutation(ops, deployment, change, message):
    parser, _ = ops
    root, config = deployment
    change(config)
    path = write_config(root, config)
    before = sorted(str(item.relative_to(root)) for item in root.rglob("*"))
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(path)
    assert sorted(str(item.relative_to(root)) for item in root.rglob("*")) == before


def test_large_native_json_uses_compact_atomic_writer_and_bounded_reader(ops, tmp_path):
    parser, _ = ops
    processes = importlib.import_module('_spec217_ops.processes')
    value = {'padding': 'c' * (85 * 1024 * 1024), 'roles': ['first', 'second']}
    path = tmp_path / 'large-requester.json'
    processes.write_json(path, value)
    assert 64 * 1024 * 1024 < path.stat().st_size < 100 * 1024 * 1024
    assert path.stat().st_mode & 0o777 == 0o600
    assert parser._read_json(path) == value
    with path.open('rb') as stream:
        assert stream.read(12) == b'{"padding":"'
    assert not list(tmp_path.glob('*.tmp'))
    oversized = tmp_path / 'oversized.json'
    with oversized.open('wb') as stream:
        stream.truncate(parser.MAX_JSON_BYTES + 1)
    with pytest.raises(parser.DeploymentConfigError, match='JSON exceeds 128 MiB'):
        parser._read_json(oversized)


def test_installed_file_tampering_and_duplicate_json_keys(ops, deployment):
    parser, _ = ops
    root, config = deployment
    path = write_config(root, config)
    (root / "release/bin/di-native-provider").write_bytes(b"changed")
    with pytest.raises(parser.DeploymentConfigError, match="identity/mode mismatch"):
        parser.load_deployment(path)
    path.write_text('{"schema": "one", "schema": "two"}')
    with pytest.raises(parser.DeploymentConfigError, match="duplicate JSON key"):
        parser.load_deployment(path)


def test_executable_mode_must_match_ledger_and_caller_access(ops, deployment):
    parser, _ = ops
    root, config = deployment
    path = write_config(root, config)
    binary = root / "release/bin/di-native-provider"
    binary.chmod(0o641)
    ledger_path = root / "installed.json"
    ledger = json.loads(ledger_path.read_text())
    ledger["files"][str(binary)]["installed"]["mode"] = 0o641
    ledger_path.write_text(json.dumps(ledger))
    with pytest.raises(parser.DeploymentConfigError, match="identity/mode mismatch"):
        parser.load_deployment(path)


def test_cluster_check_never_imports_app_or_spawns_processes(ops, deployment, monkeypatch, capsys):
    parser, cli = ops
    root, config = deployment
    path = write_config(root, config)

    def reject_spawn(*args, **kwargs):
        raise AssertionError("configuration check spawned a process")

    class RejectApp:
        def find_spec(self, fullname, path=None, target=None):
            if fullname.startswith("ndnsf_distributed_inference.app_sdk") or fullname in {"ndnsf", "_ndnsf"}:
                raise AssertionError("configuration check imported runtime")

    monkeypatch.setattr(subprocess, "Popen", reject_spawn)
    hook = RejectApp()
    sys.meta_path.insert(0, hook)
    try:
        assert cli.main(["cluster", "check", "--config", str(path)]) == 0
    finally:
        sys.meta_path.remove(hook)
    summary = json.loads(capsys.readouterr().out)
    assert summary["status"] == "CONFIGURATION_CHECKED"
    assert summary["owned_actors"] == 6
    assert "key.pem" not in json.dumps(summary)
    assert not (root / "state_root").exists()


def test_actual_wheel_namespace_cluster_check(ops, deployment):
    _, cli = ops
    root, config = deployment
    path = write_config(root, config)
    installed = Path(cli.__file__).parents[2]
    python = installed.parents[2] / 'bin/python3'
    code = """
import importlib.abc
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, sys.argv[1])
class RejectRuntime(importlib.abc.MetaPathFinder):
    def find_spec(self, fullname, path=None, target=None):
        if (fullname.startswith('ndnsf_distributed_inference.app_sdk') or
                fullname == 'ndnsf' or fullname.startswith('ndnsf.') or fullname == '_ndnsf'):
            raise AssertionError('unexpected runtime import: ' + fullname)
sys.meta_path.insert(0, RejectRuntime())
def reject_spawn(*args, **kwargs):
    raise AssertionError('check spawned a process')
subprocess.Popen = reject_spawn
import ndnsf_distributed_inference.ops.cli as cli
assert Path(sys.argv[1]) in Path(cli.__file__).resolve().parents
raise SystemExit(cli.main(['cluster', 'check', '--config', sys.argv[2]]))
"""
    result = subprocess.run([str(python), "-I", "-c", code, str(installed), str(path)],
                            cwd=root.parent, capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stdout + result.stderr
    assert json.loads(result.stdout)["status"] == "CONFIGURATION_CHECKED"
    assert not (root / "state_root").exists()

def test_security_role_lease_must_cover_issuer_lease(ops, deployment):
    # A role limit below the issuer window makes the native side reject every signed status, so the
    # schema must refuse that configuration rather than ship one that only works on paper.
    parser, _ = ops
    root, config = deployment
    security = config['security']
    security['controller_policy_lease_ms'] = 20000
    security['provider_policy_max_lease_ms'] = 6000
    with pytest.raises(parser.DeploymentConfigError):
        parser.load_deployment(write_config(root, config))
    security['provider_policy_max_lease_ms'] = 20000
    security['requester_policy_max_lease_ms'] = 20000
    parser.load_deployment(write_config(root, config))


def _independent_deployment(root, config):
    """Two independent cold/warm requests over one PreparedModel."""
    second = copy.deepcopy(config['requester']['turns'][0])
    second['output_file'] = 'evidence_root/warm-output.json'
    config['requester']['turns'].append(second)
    config['requester']['request'] = {'independent_requests': True}
    return config


def test_independent_requests_forward_two_sequential_requests(ops, deployment):
    parser, _ = ops
    root, config = deployment
    deployment_path = write_config(root, _independent_deployment(root, config))
    frozen = parser.load_deployment(deployment_path)
    assert frozen['requester']['request']['independent_requests'] is True
    assert [turn['output_file'] for turn in frozen['requester']['turns']] == [
        str(root / 'evidence_root/output.json'), str(root / 'evidence_root/warm-output.json')]
    assert 'conversation' not in frozen['requester']
    cluster = importlib.import_module('_spec217_ops.cluster')
    requester = next(actor for actor in frozen['actors'] if actor['kind'] == 'requester')
    directory = root / 'rendered'
    directory.mkdir()
    argv, _ = cluster._native_launch(frozen, requester, directory,
        dict(boot_id='a' * 32, configuration_sha256='b' * 64))
    native = json.loads((directory / 'requester.json').read_text())
    assert native['request']['independent_requests'] is True
    assert len(native['turns']) == 2
    assert not (root / 'evidence_root/warm-output.json').exists()


@pytest.mark.parametrize('change, message', [
    (lambda c: c['requester']['request'].update(independent_requests=1), 'expected boolean'),
    (lambda c: c['requester']['request'].update(independent_requests='true'), 'expected boolean'),
    (lambda c: c['requester'].update(conversation={'journal': {}, 'owner': {}}),
     'cannot be combined with conversation'),
    (lambda c: c['requester'].update(kv_handoff={}), 'cannot be combined with conversation or kv_handoff'),
    (lambda c: c['requester']['turns'][1].update(conversation_id='a' * 16),
     'forbid conversation_id and checkpoint_output_file'),
    (lambda c: c['requester']['turns'][0].update(checkpoint_output_file='evidence_root/checkpoint.json'),
     'forbid conversation_id and checkpoint_output_file'),
    (lambda c: c['requester']['turns'][1].update(output_file='evidence_root/output.json'),
     'independent request outputs must be unique'),
    (lambda c: c['requester']['turns'].pop(), 'requires exactly two turns'),
    (lambda c: c['requester']['turns'].append({'input_file': 'input.bin',
                                               'options_file': 'options.json',
                                               'output_file': 'evidence_root/third.json'}),
     'requires exactly two turns'),
    (lambda c: c['requester'].update(statistics_file='evidence_root/output.json'),
     'independent request outputs must be unique'),
    (lambda c: c['requester']['turns'][1].update(output_file='input.bin'),
     'output overlaps protected input'),
])
def test_independent_requests_reject_invalid_combinations_before_side_effects(
        ops, deployment, change, message):
    parser, _ = ops
    root, config = deployment
    _independent_deployment(root, config)
    change(config)
    path = write_config(root, config)
    before = sorted(str(item.relative_to(root)) for item in root.rglob('*'))
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(path)
    assert sorted(str(item.relative_to(root)) for item in root.rglob('*')) == before


def test_legacy_conversation_turns_keep_their_meaning(ops, conversation_deployment):
    parser, _ = ops
    root, config = conversation_deployment
    second = copy.deepcopy(config['requester']['turns'][0])
    second['output_file'] = 'evidence_root/next-output.json'
    config['requester']['turns'].append(second)
    frozen = parser.load_deployment(write_config(root, config))
    assert 'independent_requests' not in frozen['requester']['request']
    assert 'conversation' in frozen['requester']
    assert len(frozen['requester']['turns']) == 2


def test_multiple_turns_require_explicit_request_mode(ops, deployment):
    parser, _ = ops
    root, config = deployment
    requester = _independent_deployment(root, config)['requester']
    del requester['request']['independent_requests']
    path = write_config(root, config)
    before = sorted(root.rglob('*'))
    with pytest.raises(parser.DeploymentConfigError, match='multiple turns require conversation'):
        parser.load_deployment(path)
    assert sorted(root.rglob('*')) == before


@pytest.mark.parametrize("mode", ["TOKEN_DIAGNOSTIC", "TOKEN_FINAL"])
def test_workload_is_forwarded_with_independent_full_result_inputs(ops, deployment, mode):
    parser, _ = ops
    root, config = deployment
    requester = _independent_deployment(root, config)['requester']
    workload = {'mode': 'open-loop', 'concurrency': 2, 'interval_ms': 25}
    requester['request'] = {'workload': workload, 'generation_mode': mode}
    frozen = parser.load_deployment(write_config(root, config))
    assert frozen['requester']['request']['workload'] == workload
    cluster = importlib.import_module('_spec217_ops.cluster')
    actor = next(actor for actor in frozen['actors'] if actor['kind'] == 'requester')
    output = root / 'rendered'
    output.mkdir()
    cluster._native_launch(frozen, actor, output,
        dict(boot_id='a' * 32, configuration_sha256='b' * 64))
    native = json.loads((output / 'requester.json').read_text())
    assert native['request']['workload'] == workload
    assert native['request']['generation_mode'] == mode
    assert len(native['turns']) == 2


@pytest.mark.parametrize(('workload', 'extra', 'message'), [
    ({'mode': 'closed-loop', 'concurrency': 1},
     {'generation_mode': 'TOKEN_FINAL', 'output_mode': 'TOKEN_STREAMING'},
     'TOKEN_FINAL requires a full result'),
    ({'mode': 'open-loop', 'concurrency': 1}, {}, 'invalid concurrency or arrival interval'),
    ({'mode': 'closed-loop', 'concurrency': 33}, {}, 'invalid concurrency or arrival interval'),
    ({'mode': 'closed-loop', 'concurrency': 2}, {'output_mode': 'TOKEN_STREAMING'},
     'requires independent inline full-result turns'),
    ({'mode': 'closed-loop', 'concurrency': 2}, {'independent_requests': True},
     'requires independent inline full-result turns'),
])
def test_workload_rejects_incompatible_bounds_before_launch(ops, deployment, workload, extra, message):
    parser, _ = ops
    root, config = deployment
    config['requester']['request'] = dict(extra, workload=workload)
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))


def test_same_node_providers_require_distinct_gpu_devices(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config['nodes'][0]['gpu_devices'] = ['0', '1']
    providers = [actor for actor in config['actors'] if actor['kind'] == 'provider']
    for index, provider in enumerate(providers):
        provider['resources']['gpu_devices'] = [str(index)]
        provider.setdefault('parameters', {})['offer-backend'] = 'onnxruntime-cuda'
    frozen = parser.load_deployment(write_config(root, config))
    assert [actor['resources']['gpu_devices'] for actor in frozen['actors']
            if actor['kind'] == 'provider'] == [['0'], ['1']]
    assert len(frozen['nodes']) == 1
    providers[1]['resources']['gpu_devices'] = ['0']
    with pytest.raises(parser.DeploymentConfigError, match='shared device'):
        parser.load_deployment(write_config(root, config))
def test_security_role_policy_ranges_are_enforced(ops, deployment):
    # The range checks must key the unscoped security names; an earlier revision prefixed the lookup
    # with "security." so every bound was silently skipped.
    parser, _ = ops
    root, config = deployment
    security = config['security']
    for name, value in (('requester_policy_max_lease_ms', 300001),
                        ('provider_policy_max_lease_ms', 400000),
                        ('requester_policy_revalidation_period_ms', 600001),
                        ('provider_policy_revalidation_period_ms', 999)):
        security[name] = value
        with pytest.raises(parser.DeploymentConfigError):
            parser.load_deployment(write_config(root, config))
        security.pop(name)
    security['requester_policy_max_lease_ms'] = 300000
    security['provider_policy_max_lease_ms'] = 300000
    security['requester_policy_revalidation_period_ms'] = 600000
    security['provider_policy_revalidation_period_ms'] = 1000
    parser.load_deployment(write_config(root, config))


def test_apply_slurm_placement_supports_multi_gpu_provider_placement(monkeypatch, tmp_path):
    monkeypatch.syspath_prepend(str(ROOT / 'Experiments'))
    spec = importlib.util.spec_from_file_location(
        '_spec271_prepare_native_deployment',
        ROOT / 'Experiments/prepare-native-deployment.py',
    )
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)

    base_config = {
        'network': {'group': '/spec271/group', 'routes': []},
        'actors': [
            {'id': 'controller', 'kind': 'controller', 'node': 'a', 'identity': '/spec271/ctrl',
             'resources': {'cpus': 1, 'gpu_devices': [], 'allow_sharing': False}, 'parameters': {}},
            {'id': 'requester', 'kind': 'requester', 'node': 'a', 'identity': '/spec271/req',
             'resources': {'cpus': 1, 'gpu_devices': [], 'allow_sharing': False}, 'parameters': {}},
            {'id': 'provider-0', 'kind': 'provider', 'node': 'a', 'identity': '/spec271/p0',
             'resources': {'cpus': 2, 'gpu_devices': [], 'allow_sharing': False}, 'parameters': {}},
            {'id': 'provider-1', 'kind': 'provider', 'node': 'b', 'identity': '/spec271/p1',
             'resources': {'cpus': 2, 'gpu_devices': [], 'allow_sharing': False}, 'parameters': {}},
            {'id': 'provider-2', 'kind': 'provider', 'node': 'c', 'identity': '/spec271/p2',
             'resources': {'cpus': 2, 'gpu_devices': [], 'allow_sharing': False}, 'parameters': {}},
        ],
    }
    placement = {
        'platform': {'kind': 'slurm-apptainer', 'slurm': {'gpu': {'count': 2}}},
        'release': {'prefix': '/opt/ndnsf-di/current', 'manifest': '/img/release.json'},
        'nodes': [
            {'id': 'gpu0', 'host': 'itiger03', 'cpus': 8, 'gpu_devices': ['allocated:0', 'allocated:1']},
            {'id': 'gpu1', 'host': 'itiger06', 'cpus': 8, 'gpu_devices': ['allocated:0', 'allocated:1']},
        ],
        'provider_slots': [[0, 0], [0, 1], [1, 0]],
    }

    cfg = copy.deepcopy(base_config)
    module.apply_slurm_placement(cfg, placement)
    by_id = {actor['id']: actor for actor in cfg['actors']}
    assert by_id['provider-0']['node'] == 'gpu0'
    assert by_id['provider-0']['resources']['gpu_devices'] == ['allocated:0']
    assert by_id['provider-1']['node'] == 'gpu0'
    assert by_id['provider-1']['resources']['gpu_devices'] == ['allocated:1']
    assert by_id['provider-2']['node'] == 'gpu1'
    assert by_id['provider-2']['resources']['gpu_devices'] == ['allocated:0']
    assert all(by_id[p]['parameters']['offer-backend'] == 'onnxruntime-cuda'
               for p in ('provider-0', 'provider-1', 'provider-2'))
    # Cross-node routes must cover actors on both nodes
    route_pairs = {(r['from'], r['to'], r['prefix']) for r in cfg['network']['routes']}
    assert ('gpu0', 'gpu1', '/spec271/p2') in route_pairs
    assert ('gpu1', 'gpu0', '/spec271/p0') in route_pairs
    assert ('gpu1', 'gpu0', '/spec271/p1') in route_pairs

    split = copy.deepcopy(base_config)
    split['actors'][1]['external'] = True
    module.apply_slurm_placement(split, dict(placement, external_providers=['provider-0'],
                                            provider_slots=[[0, 0], [1, 0]]))
    by_id = {actor['id']: actor for actor in split['actors']}
    assert tuple(by_id['provider-0']) == ('id', 'kind', 'identity', 'external')
    assert by_id['provider-0']['external'] and by_id['requester']['external']
    assert by_id['provider-1']['node'] == 'gpu0' and by_id['provider-2']['node'] == 'gpu1'
    assert {row['prefix'] for row in split['network']['routes']}.isdisjoint(
        {'/spec271/p0', '/spec271/req'})

    # Reusing one device for two Providers must be rejected by the loader.
    dup_placement = copy.deepcopy(placement)
    dup_placement['provider_slots'] = [[0, 0], [0, 0], [1, 0]]
    dup_path = tmp_path / 'duplicate-slots.json'
    dup_path.write_text(json.dumps(dup_placement))
    with pytest.raises(ValueError, match='PROVIDER_SLOT_REUSED'):
        module.load_slurm_placement(dup_path)

    # A slot index outside the node list must be rejected by the loader.
    bad_node = copy.deepcopy(placement)
    bad_node['provider_slots'] = [[0, 0], [0, 1], [9, 0]]
    bad_path = tmp_path / 'invalid-slot.json'
    bad_path.write_text(json.dumps(bad_node))
    with pytest.raises(ValueError, match='PROVIDER_SLOTS_INVALID'):
        module.load_slurm_placement(bad_path)


def test_cuda_runtime_options_are_validated(ops, deployment):
    parser, _ = ops
    root, config = deployment
    providers = [actor for actor in config['actors'] if actor['kind'] == 'provider']
    providers[0].setdefault('parameters', {})
    providers[0]['parameters']['cuda-arena-strategy'] = 'kSameAsRequested'
    providers[0]['parameters']['cuda-gpu-mem-limit-mb'] = 3072
    frozen = parser.load_deployment(write_config(root, config))
    frozen_provider = [actor for actor in frozen['actors']
                       if actor['kind'] == 'provider'][0]
    assert frozen_provider['parameters']['cuda-arena-strategy'] == 'kSameAsRequested'
    assert frozen_provider['parameters']['cuda-gpu-mem-limit-mb'] == 3072
    providers[0]['parameters']['cuda-arena-strategy'] = 'default'
    with pytest.raises(parser.DeploymentConfigError, match='cuda-arena-strategy'):
        parser.load_deployment(write_config(root, config))
    providers[0]['parameters']['cuda-arena-strategy'] = 'kSameAsRequested'
    providers[0]['parameters']['cuda-gpu-mem-limit-mb'] = 0
    with pytest.raises(parser.DeploymentConfigError, match='cuda-gpu-mem-limit-mb'):
        parser.load_deployment(write_config(root, config))
    providers[0]['parameters']['cuda-gpu-mem-limit-mb'] = 70000
    with pytest.raises(parser.DeploymentConfigError, match='cuda-gpu-mem-limit-mb'):
        parser.load_deployment(write_config(root, config))


def test_shared_gpu_device_requires_explicit_sharing(ops, deployment):
    parser, _ = ops
    root, config = deployment
    config['nodes'][0]['gpu_devices'] = ['0']
    providers = [actor for actor in config['actors'] if actor['kind'] == 'provider']
    for actor in providers:
        actor['resources'].update(gpu_devices=['0'], allow_sharing=False)
    with pytest.raises(parser.DeploymentConfigError,
                       match='shared device requires explicit sharing'):
        parser.load_deployment(write_config(root, config))
    for actor in providers:
        actor['resources']['allow_sharing'] = True
    frozen = parser.load_deployment(write_config(root, config))
    assert [actor['resources']['gpu_devices'] for actor in frozen['actors']
            if actor['kind'] == 'provider'] == [['0'], ['0']]


def _spec295_calibration(root, schema=None, raw=None):
    path = root / "spec295-calibration.json"
    payload = raw if raw is not None else json.dumps(
        {"schema": schema or "ndnsf-di-cpu-calibration-v2"}).encode()
    path.write_bytes(payload)
    return dict(path=path.name, sha256="sha256:" + hashlib.sha256(payload).hexdigest())


def _spec295_adaptive_deployment(root, config, *, score="request-cost-v2",
                                 profile=True, adaptive=True):
    """A MiniNDN deployment whose catalog requests the Spec 295 adaptive splitter."""
    _independent_deployment(root, config)
    request = config["requester"]["request"]
    request.update(
        placement_strategy="native-observation-aware-v4", max_candidates=8,
        max_policy_ms=2000, independent_requests=True,
        placement_score_mode=score, require_resource_evidence=True,
        placement_calibration=_spec295_calibration(root))
    for row in config["actors"]:
        if row["kind"] == "provider":
            row["resources"]["gpu_devices"] = []
    catalog = config["requester"]["catalog"]
    catalog["splitter"] = {
        "kind": "QWEN", "roles": ["/LLM/Pipeline/Stage/0"],
        "layer_ranges": [[0, 28]], "tensor_degrees": [1]}
    if adaptive:
        catalog["splitter"]["adaptive"] = True
    if profile:
        catalog["splitter"]["layer_resource_profile"] = {
            "layers": 28, "hidden": 1024, "vocab": 151936,
            "weight_bytes": 985894912, "embedding_bytes": 200000000,
            "kv_bytes_per_token": 131072, "activation_bytes": 536870912,
            "workspace_bytes": 536870912, "transient_bytes": 536870912}
    return config


def test_spec295_request_cost_v2_accepts_v2_calibration_and_turns(ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config, adaptive=False)
    request = config["requester"]["request"]
    request["expected_turns"] = 5
    loaded = parser.load_deployment(write_config(root, config))
    assert loaded["requester"]["request"]["placement_score_mode"] == "request-cost-v2"
    assert loaded["requester"]["request"]["expected_turns"] == 5
    assert loaded["requester"]["request"]["max_policy_ms"] == 2000
    # Native parsing owns row validation for both CPU and heterogeneous tables.
    for schema, raw in (("ndnsf-di-hetero-calibration-v1", None),
                        ("ndnsf-di-cpu-calibration-v1", None), (None, b"{}")):
        request["placement_calibration"] = _spec295_calibration(root, schema, raw)
        assert parser.load_deployment(write_config(root, config))[
            "requester"]["request"]["placement_calibration"]["sha256"].startswith("sha256:")


@pytest.mark.parametrize("change, message", [
    ({"expected_turns": 0}, "expected_turns"),
    ({"expected_turns": True}, "expected_turns"),
    ({"expected_turns": "5"}, "expected_turns"),
    ({"queue_wait_bound_ms_per_item": 0}, "queue_wait_bound_ms_per_item"),
    ({"queue_wait_bound_ms_per_item": -1}, "queue_wait_bound_ms_per_item"),
    ({"queue_wait_bound_ms_per_item": True}, "queue_wait_bound_ms_per_item"),
    ({"max_policy_ms": 2001}, "max_policy_ms"),
    ({"max_policy_ms": 0}, "max_policy_ms"),
])
def test_spec295_request_cost_v2_rejects_out_of_range_fields(
        ops, minindn_deployment, change, message):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config, adaptive=False)
    config["requester"]["request"].update(change)
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))


def test_spec295_request_cost_v2_requires_calibration(ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config, adaptive=False)
    config["requester"]["request"].pop("placement_calibration")
    with pytest.raises(parser.DeploymentConfigError, match="placement_calibration"):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize("raw, message", [
    (b"not json", "placement_calibration"),
    (b"[]", "placement_calibration"),
    (b'{"schema":"ndnsf-di-cpu-calibration-v9"}', "placement_calibration"),
])
def test_spec295_rejects_malformed_or_unknown_calibration(ops, minindn_deployment, raw, message):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config, adaptive=False)
    config["requester"]["request"]["placement_calibration"] = _spec295_calibration(
        root, raw=raw)
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))


def test_spec295_adaptive_catalog_accepts_request_cost_v2(ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config)
    loaded = parser.load_deployment(write_config(root, config))
    request = loaded["requester"]["request"]
    assert request["placement_score_mode"] == "request-cost-v2"
    assert request["max_candidates"] == 8
    assert request["max_policy_ms"] == 2000
    assert loaded["requester"]["catalog"]["splitter"]["adaptive"] is True
    assert loaded["requester"]["catalog"]["splitter"]["layer_resource_profile"]["layers"] == 28
    # A request-level queue-wait hint is accepted as a positive number.
    config["requester"]["request"]["queue_wait_bound_ms_per_item"] = 12.5
    assert parser.load_deployment(write_config(root, config))[
        "requester"]["request"]["queue_wait_bound_ms_per_item"] == 12.5


def _spec295_sampling():
    return dict(mode="RANDOM_FEASIBLE", version=1, phase="AFTER_ACK",
                levels=["mode", "stage_degrees", "partition", "ordered_placement"],
                split="train", environment="toy", group="test-group", initial_digest="init",
                purpose="primary", primary_cap=1, history=[], draw=0, check_budget=512,
                seed_hex="1212121212121212", order_seed_hex="3434343434343434",
                without_replacement=True, use_policy_scores=False, frozen_only=False)


def test_spec295_wan_sampling_preserves_v4_and_full_child_requests(ops, deployment):
    parser, _ = ops
    root, config = deployment
    _tiger_config(root, config)
    requester = _slurm_wan_requester(root, config)
    requester["catalog"]["splitter"] = {"kind": "ONNX_SOURCE"}
    requester.pop("fixed_placement", None)
    request = requester.setdefault("request", {})
    request.update(sampling=_spec295_sampling(), placement_strategy="native-observation-aware-v4",
                   require_resource_evidence=True)
    loaded = parser.load_deployment(write_config(root, config))
    assert loaded["requester"]["request"]["sampling"] == request["sampling"]
    for target, field, invalid in [
            (request, "require_resource_evidence", False),
            (requester["wan_generation"], "single_request", True),
            (requester["catalog"]["splitter"], "kind", "OTHER")]:
        previous = target.get(field, False)
        target[field] = invalid
        with pytest.raises(parser.DeploymentConfigError, match="sampling"):
            parser.load_deployment(write_config(root, config))
        target[field] = previous


def test_spec295_sampling_uses_bounded_v4_collection(ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config)
    sampling = _spec295_sampling()
    request = config["requester"]["request"]
    request["sampling"] = sampling
    loaded = parser.load_deployment(write_config(root, config))
    assert loaded["requester"]["request"]["sampling"] == sampling
    control = dict(sampling, mode="FIXED_CONTROL", split="control", purpose="control",
                   control_action=["Single", [1], [[28], [[]]], [["/p", "onnxruntime-cpu", "cpu"]]])
    request["sampling"] = control
    assert parser.load_deployment(write_config(root, config))["requester"]["request"]["sampling"] == control
    for change in (dict(mode="RANDOM_FEASIBLE"), dict(split="train"), dict(purpose="primary"),
                   dict(prior_attempts=1), dict(control_action=[])):
        request["sampling"] = dict(control, **change)
        with pytest.raises(parser.DeploymentConfigError, match="sampling"):
            parser.load_deployment(write_config(root, config))
    for change in (dict(check_budget=4097), dict(seed_hex=42), dict(candidates=[]),
                   dict(split="test"), dict(draw=1), dict(use_policy_scores=True)):
        request["sampling"] = dict(sampling, **change)
        with pytest.raises(parser.DeploymentConfigError, match="sampling"):
            parser.load_deployment(write_config(root, config))


def test_spec295_adaptive_catalog_with_legacy_score_mode_is_bounded(ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(
        root, config, score="preparation-and-network")
    request = config["requester"]["request"]
    request.pop("placement_calibration")
    request["max_policy_ms"] = 1000
    assert parser.load_deployment(write_config(root, config))[
        "requester"]["request"]["max_policy_ms"] == 1000
    request["max_policy_ms"] = 2001
    with pytest.raises(parser.DeploymentConfigError, match="max_policy_ms"):
        parser.load_deployment(write_config(root, config))


@pytest.mark.parametrize("change, message", [
    ({"max_policy_ms": 2001}, "max_policy_ms"),
    ({"max_policy_ms": 60000}, "max_policy_ms"),
    ({"max_candidates": 1}, "max_candidates"),
    ({"max_candidates": 17}, "max_candidates"),
    ({"max_candidates": None}, "max_candidates"),
    ({"max_policy_ms": None}, "max_policy_ms"),
])
def test_spec295_adaptive_catalog_rejects_unbounded_search(
        ops, minindn_deployment, change, message):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config)
    request = config["requester"]["request"]
    for key, value in change.items():
        if value is None:
            request.pop(key)
        else:
            request[key] = value
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))


def test_spec295_adaptive_catalog_requires_layer_resource_profile(ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config, profile=False)
    with pytest.raises(parser.DeploymentConfigError, match="layer_resource_profile"):
        parser.load_deployment(write_config(root, config))
    profile = config["requester"]["catalog"]["splitter"].setdefault(
        "layer_resource_profile", {})
    profile.update(layers=28, hidden=1024, vocab=151936, weight_bytes=985894912,
                   embedding_bytes=200000000, kv_bytes_per_token=131072,
                   activation_bytes=536870912, workspace_bytes=536870912,
                   transient_bytes=536870912)
    assert parser.load_deployment(write_config(root, config))["requester"][
        "catalog"]["splitter"]["layer_resource_profile"]["layers"] == 28


@pytest.mark.parametrize("change, message", [
    ({"layers": 0}, "layer_resource_profile"),
    ({"layers": True}, "layer_resource_profile"),
    ({"hidden": -1}, "layer_resource_profile"),
    ({"kv_bytes_per_token": -1}, "layer_resource_profile"),
    ({"weight_bytes": 1.5}, "layer_resource_profile"),
    ({"unknown": 1}, "layer_resource_profile"),
    ({"ref_context_tokens": 0}, "layer_resource_profile"),
])
def test_spec295_rejects_invalid_layer_resource_profile(
        ops, minindn_deployment, change, message):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config)
    profile = config["requester"]["catalog"]["splitter"]["layer_resource_profile"]
    if "ref_context_tokens" in change:
        profile.pop("kv_bytes_per_token", None)
        profile["kv_bytes_at_ref_context"] = 16 * 1024 * 1024
    profile.update(change)
    with pytest.raises(parser.DeploymentConfigError, match=message):
        parser.load_deployment(write_config(root, config))


def test_spec295_layer_resource_profile_accepts_ref_context_alternative(
        ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    config = _spec295_adaptive_deployment(root, config)
    profile = config["requester"]["catalog"]["splitter"]["layer_resource_profile"]
    profile.pop("kv_bytes_per_token")
    profile.update(ref_context_tokens=128, kv_bytes_at_ref_context=16 * 1024 * 1024)
    assert parser.load_deployment(write_config(root, config))["requester"]["catalog"][
        "splitter"]["layer_resource_profile"]["ref_context_tokens"] == 128


@pytest.mark.parametrize("link, accepted", [
    ({"jitter_us": 0}, True), ({"jitter_us": 1000}, True), ({"jitter_us": 100000}, True),
    ({"loss_percent": 0}, True), ({"loss_percent": 1}, True),
    ({"loss_percent": 2.5}, True), ({"loss_percent": 100}, True),
    ({"jitter_us": 1000, "loss_percent": 1.5}, True),
    ({"jitter_us": -1}, False), ({"jitter_us": 100001}, False),
    ({"jitter_us": True}, False), ({"jitter_us": "5"}, False), ({"jitter_us": 1.5}, False),
    ({"loss_percent": -0.1}, False), ({"loss_percent": 100.1}, False),
    ({"loss_percent": True}, False), ({"loss_percent": "1"}, False),
])
def test_minindn_egress_optional_jitter_and_loss(ops, minindn_deployment, link, accepted):
    parser, _ = ops
    base, config = minindn_deployment
    row = {"from": "a", "to": "b", "mbps": 20, "delay_us": 500,
           "queue_packets": 100, **link}
    config["platform"]["egress"] = [row]
    if accepted:
        loaded = parser.load_deployment(write_config(base, config))
        assert loaded["platform"]["egress"] == [row]
    else:
        with pytest.raises(parser.DeploymentConfigError, match="platform.egress"):
            parser.load_deployment(write_config(base, config))


def test_spec295_minindn_netem_arguments_keep_defaults_and_add_optional_fields(
        ops, minindn_deployment):
    parser, _ = ops
    module = importlib.import_module("_spec217_ops.minindn")
    base = {"queue_packets": 100, "delay_us": 500, "mbps": 20}
    assert module.egress_netem_arguments(base, 20, "a-eth0") == [
        "tc", "qdisc", "replace", "dev", "a-eth0", "root", "handle", "7:",
        "netem", "limit", "100", "delay", "500us", "rate", "20mbit"]
    assert module.egress_netem_arguments(
        dict(base, jitter_us=1000), 20, "a-eth0") == [
        "tc", "qdisc", "replace", "dev", "a-eth0", "root", "handle", "7:",
        "netem", "limit", "100", "delay", "500us", "1000us", "rate", "20mbit"]
    assert module.egress_netem_arguments(
        dict(base, loss_percent=2.5), 20, "a-eth0") == [
        "tc", "qdisc", "replace", "dev", "a-eth0", "root", "handle", "7:",
        "netem", "limit", "100", "delay", "500us", "rate", "20mbit", "loss", "2.5%"]
    assert module.egress_netem_arguments(
        dict(base, jitter_us=0, loss_percent=0), 20, "a-eth0") == [
        "tc", "qdisc", "replace", "dev", "a-eth0", "root", "handle", "7:",
        "netem", "limit", "100", "delay", "500us", "0us", "rate", "20mbit",
        "loss", "0%"]
    assert module.egress_netem_arguments(
        dict(base, jitter_us=100, loss_percent=1), 50, "a-eth0") == [
        "tc", "qdisc", "replace", "dev", "a-eth0", "root", "handle", "7:",
        "netem", "limit", "100", "delay", "500us", "100us", "rate", "50mbit",
        "loss", "1%"]


def test_spec295_minindn_shape_applies_optional_jitter_and_loss(
        ops, minindn_deployment, monkeypatch, tmp_path):
    parser, _ = ops
    module = importlib.import_module("_spec217_ops.minindn")
    base, config = minindn_deployment
    row = {"from": "a", "to": "b", "mbps": 20, "delay_us": 500,
           "queue_packets": 100, "jitter_us": 1000, "loss_percent": 1.5}
    config["platform"]["egress"] = [row]
    loaded = parser.load_deployment(write_config(base, config))
    state = dict(boot_id="a" * 32, configuration_sha256="b" * 64)
    directory = tmp_path / "shape"
    module.cluster._private_directory(directory)
    facility = module.MiniNdnFacility(loaded, directory, state, time.monotonic() + 10)
    facility.egress = [("a", "a-eth0", "10.0.0.2", loaded["platform"]["egress"][0])]
    calls = []

    class Child:
        returncode = 0
        def __init__(self, argv):
            self.argv = argv
        def communicate(self, **kwargs):
            if self.argv[1:4] == ["-j", "route", "get"]:
                return b'[{"dev":"a-eth0"}]', b""
            if self.argv[1:3] == ["-j", "-s"]:
                return b'[{"kind":"netem","handle":"7:","root":true}]', b""
            return b"", b""
        def poll(self):
            return 0
        def wait(self):
            return 0

    def launch(source):
        def run(argv, **kwargs):
            calls.append((source, list(argv)))
            return Child(list(argv))
        return run

    monkeypatch.setattr(facility, "launcher", launch)
    facility.shape(directory, lambda: None, "initial")
    netem = [argv for source, argv in calls if "netem" in argv]
    assert netem == [["tc", "qdisc", "replace", "dev", "a-eth0", "root",
                      "handle", "7:", "netem", "limit", "100", "delay",
                      "500us", "1000us", "rate", "20mbit", "loss", "1.5%"]]
    evidence = json.loads((directory / "egress-initial.json").read_text())
    assert evidence["interfaces"][0]["target"] == loaded["platform"]["egress"][0]


def test_spec295_provider_queue_wait_bound_parameter(ops, minindn_deployment):
    parser, _ = ops
    root, config = minindn_deployment
    provider = next(actor for actor in config["actors"] if actor["kind"] == "provider")
    provider.setdefault("parameters", {})["queue-wait-bound-ms-per-item"] = 0
    assert parser.load_deployment(write_config(root, config))["actors"][-2][
        "parameters"]["queue-wait-bound-ms-per-item"] == 0
    provider["parameters"]["queue-wait-bound-ms-per-item"] = 25
    assert parser.load_deployment(write_config(root, config))["actors"][-2][
        "parameters"]["queue-wait-bound-ms-per-item"] == 25
    provider["parameters"]["queue-wait-bound-ms-per-item"] = -1
    with pytest.raises(parser.DeploymentConfigError, match="queue-wait-bound-ms-per-item"):
        parser.load_deployment(write_config(root, config))


def test_slurm_managed_nfd_checks_both_listeners_and_socket_bytes(ops):
    import socket
    container = importlib.import_module('_spec217_ops.container')
    check = container.check_nfd_listeners
    with pytest.raises(container.cluster.ClusterError, match='SOCKET_PATH_TOO_LONG'):
        check(dict(socket='é' * 54, port=0))
    for kind in (socket.SOCK_STREAM, socket.SOCK_DGRAM):
        with socket.socket(socket.AF_INET, kind) as occupied:
            occupied.bind(('', 0))
            with pytest.raises(OSError):
                check(dict(socket='/tmp/n.sock', port=occupied.getsockname()[1]))
    check(dict(socket='/tmp/n.sock', port=0))


@pytest.mark.parametrize('fault', ['old-boot', 'wrong-config', 'wrong-prefix', 'route', 'valid',
                                   'peer', 'peer-wrong-site', 'peer-job', 'peer-wrong-address'])
def test_minindn_uplink_binds_remote_window_and_routes(ops, tmp_path, monkeypatch, fault):
    module = importlib.import_module('_spec217_ops.minindn')
    binding = dict(configuration_sha256='a' * 64, release_sha256='b' * 64)
    address = '192.0.2.3'
    identity = dict(binding, boot_id='b1')
    if fault.startswith('peer'):
        address = '127.0.0.1'
        binding['deployment_id'] = 'site1'
        identity['deployment_id'] = 'site2' if fault == 'peer-wrong-site' else 'site1'
    if 'deployment_id' not in binding or fault == 'peer-job':
        identity['job_id'] = '123'
    (tmp_path / 'requester-edge.json').write_text(json.dumps(dict(identity, address=address, port=6363)))
    remote = '192.0.2.4' if fault == 'peer-wrong-address' else address
    window = dict(identity, ready_at=time.time(), seconds=120,
                  requester_edge=dict(local=f'tcp4://{address}:6363', remote=f'tcp4://{remote}:4263',
                                      prefixes=['/local', '/group']))
    if fault == 'old-boot':
        window['boot_id'] = 'b0'
    elif fault == 'wrong-config':
        window['configuration_sha256'] = 'c' * 64
    elif fault == 'wrong-prefix':
        window['requester_edge']['prefixes'] = ['/other', '/group']
    (tmp_path / 'service-window.json').write_text(json.dumps(window))
    with socket.socket() as tcp, socket.socket(socket.AF_UNIX) as stream:
        stream.bind(str(tmp_path / 'forward.sock'))
        tcp.bind(('127.0.0.1', 0))
        tcp.listen()
        port = tcp.getsockname()[1]
        config = dict(platform=dict(uplink=dict(binding, directory=str(tmp_path), node='gw', port=port)),
                      network=dict(group='/group'), actors=[dict(identity='/remote', external=True),
                                                          dict(identity='/local', external=False)],
                      nodes=[dict(id='gw', host='gw', nfd=dict(socket='/tmp/test.sock'))])
        facility = module.MiniNdnFacility(config, tmp_path,
                                          dict(boot_id='x', configuration_sha256='y'), time.monotonic()+5)
        monkeypatch.setattr(module.shutil, 'which', lambda name: '/usr/bin/socat')
        monkeypatch.setattr(module.time, 'sleep', lambda delay: None)

        def manage(gateway, argv):
            assert gateway == 'gw'
            output = ''
            if argv[1:3] == ['face', 'list']:
                output = 'faceid=299 remote=tcp4://127.0.0.1:%d' % port
            if argv[1:3] == ['route', 'list']:
                output = 'prefix=/group nexthop=299\nprefix=/remote nexthop=' + (
                    '298' if fault == 'route' else '299')
            return SimpleNamespace(returncode=0), output

        def guard():
            assert time.monotonic() < facility.deadline

        def spawn(*args):
            return SimpleNamespace(pid=os.getpid(), poll=lambda: None), {}

        facility.management = manage
        if fault in ('valid', 'peer'):
            facility.connect_uplink(tmp_path, guard, spawn, [])
            assert json.loads((tmp_path / 'uplink.json').read_text())['face'] == '299'
        else:
            with pytest.raises(module.cluster.ClusterError, match='MININDN_UPLINK_'):
                facility.connect_uplink(tmp_path, guard, spawn, [])
            assert not (tmp_path / 'uplink.json').exists()


def test_minindn_source_cache_external_provider_needs_dedicated_gateway(ops, minindn_deployment):
    parser, _ = ops
    base, config = minindn_deployment
    config['actors'] = [actor for actor in config['actors'] if actor['kind'] != 'repo']
    for actor in config['actors']:
        if actor['id'] in ('controller', 'authority', 'p1'):
            for key in ('resources', 'parameters', 'credential_home', 'node'):
                actor.pop(key, None)
            actor['external'] = True
    config['artifact_authority'] = {}
    config['security'].pop('controller_policy')
    cache = base / 'source'
    cache.mkdir(mode=0o700)
    (cache / 'cache-identity.json').write_text('{}')
    config['requester']['model_input'] = dict(mode='source-cache', source_directory=str(cache),
                                             source_namespace='sha256:' + 'c' * 64)
    with pytest.raises(parser.DeploymentConfigError, match='requires managed Providers'):
        parser.load_deployment(write_config(base, config))
    edge = base / 'e'
    edge.mkdir(mode=0o700)
    config['platform']['uplink'] = dict(node='a', directory=str(edge), port=16362,
                                        configuration_sha256='a' * 64, release_sha256='b' * 64)
    with pytest.raises(parser.DeploymentConfigError, match='dedicated NFD gateway'):
        parser.load_deployment(write_config(base, config))
    config['platform']['uplink']['node'] = 'b'
    loaded = parser.load_deployment(write_config(base, config))
    assert loaded['platform']['uplink']['node'] == 'b'


@pytest.mark.parametrize('site', ['workstation', 'allocation'])
@pytest.mark.parametrize('valid', [True, False])
def test_slurm_workstation_repo_requires_selection(ops, minindn_deployment, site, valid):
    parser, _ = ops
    root, config = minindn_deployment
    if site == 'allocation':
        config['nodes'] = config['nodes'][:1]
        _tiger_config(root, config)
        config['requester'] = {}
        config['service_window_seconds'] = 60
        config['requester_edge'] = dict(node='a', peer_ipv4='192.0.2.2')
        external = {'requester', 'repo', 'p0'}
    else:
        edge = root / 'edge'
        edge.mkdir(mode=0o700)
        config['platform']['uplink'] = dict(node='b', directory=str(edge), port=16362,
                                            configuration_sha256='a' * 64, release_sha256='b' * 64)
        config['artifact_authority'] = {}
        del config['security']['controller_policy']
        external = {'controller', 'authority', 'p1'}
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({'/test/p0': 'key.pem', '/test/p1': 'key.pem'}))
    keys = Path('/remote/inputs') if site == 'allocation' else root
    for actor in config['actors']:
        if actor['id'] in external:
            for key in ('node', 'credential_home', 'resources', 'parameters'):
                actor.pop(key, None)
            actor['external'] = True
        elif actor['kind'] == 'provider':
            actor['node'] = 'a'
            if valid:
                actor['parameters'] = {'selection-provisioned': True,
                                       'selection-offer-key-file': str(keys / 'key.pem'),
                                       'grant-authority-public-key': str(keys / 'key.pem'),
                                       'recipient-key-map': str(keys / 'recipients.json')}
    path = write_config(root, config)
    if not valid:
        with pytest.raises(parser.DeploymentConfigError, match='platform.uplink|requester_edge'):
            parser.load_deployment(path)
        return
    frozen = parser.load_deployment(path)
    assert {a['id'] for a in frozen['actors'] if a['external']} == external


def test_container_mounts_source_cache_tokenizer_read_only(node_container):
    config, container, frozen, _, _ = node_container
    cache = frozen.parent.parent / 'test-cache'
    container.cluster._private_directory(cache / 'objects')
    tokenizer = frozen.parent.parent / 'fixture-tokenizer.json'
    tokenizer.write_text('{}')
    digest = 'sha256:' + hashlib.sha256(tokenizer.read_bytes()).hexdigest()
    request = config['requester']
    request['model_input'] = dict(mode='source-cache', source_directory=str(cache),
                                  source_namespace='sha256:' + 'c' * 64)
    request['catalog']['publication'] = dict(tokenizer_digest=digest)
    request['request'].update(tokenizer_digest=digest, tokenizer_file=str(tokenizer))
    requester = next(a for a in config['actors'] if a['kind'] == 'requester')
    container.cluster.write_json(frozen, config)
    mounts = container.role_mounts(config, frozen, requester)[3]
    assert mounts[tokenizer] == 'ro'
    assert mounts[cache / 'objects'] == 'rw'
    tokenizer.unlink()
    with pytest.raises(container.cluster.ClusterError, match='INPUT_FILE_MISSING'):
        container.role_mounts(config, frozen, requester)


@pytest.mark.parametrize('case', ['valid', 'no-external-provider', 'no-edge', 'no-cache',
                                  'own-requester', 'busy-gateway', 'nonlocal', 'duplicate-repo',
                                  'remote-repo', 'local-repo', 'unprovisioned-repo'])
def test_minindn_peer_window_requires_owned_services(ops, minindn_deployment, case):
    parser, _ = ops
    root, config = minindn_deployment
    edge = root / 'edge'
    edge.mkdir(mode=0o700)
    config['nodes'][1]['nfd']['address'] = '127.0.0.1'
    config['service_window_seconds'] = 60
    if case != 'no-edge':
        config['requester_edge'] = dict(node='b', peer_ipv4='127.0.0.1', directory=str(edge))
    if case == 'nonlocal':
        config['requester_edge']['peer_ipv4'] = '192.0.2.9'
    if not case.endswith('-repo'):
        config['actors'] = [a for a in config['actors'] if a['kind'] != 'repo']
    if case != 'own-requester':
        config['requester'] = {}
    for actor in config['actors']:
        external = ((actor['kind'] == 'repo' and case == 'remote-repo') or
                    (actor['kind'] == 'requester' and case != 'own-requester') or
                    (actor['id'] == 'p1' and case != 'no-external-provider'))
        if external:
            for key in ('resources', 'parameters', 'credential_home', 'node'):
                actor.pop(key, None)
            actor['external'] = True
        else:
            actor['node'] = 'b' if actor['id'] == 'p0' and case == 'busy-gateway' else 'a'
    if case in ('remote-repo', 'local-repo'):
        provider = next(a for a in config['actors'] if a['id'] == 'p0')
        source = root / 'shared'
        source.mkdir()
        (source / 'source.json').write_text('{}')
        (root / 'view.json').write_text(json.dumps(
            dict(mode='shared_verified', root=str(source), visible='all')))
        (root / 'trust-root-registry-v1.json').write_text('{}')
        (root / 'recipients.json').write_text(json.dumps({a['identity']: 'key.pem'
                                                          for a in config['actors']
                                                          if a['kind'] == 'provider'}))
        provider['parameters'] = {'selection-provisioned': True,
                                  'experiment-shared-model': 'view.json',
                                  'selection-offer-key-file': 'key.pem',
                                  'grant-authority-public-key': 'key.pem',
                                  'recipient-key-map': 'recipients.json'}
    elif case not in ('no-cache', 'unprovisioned-repo'):
        for actor in config['actors']:
            if actor['kind'] == 'provider' and not actor.get('external'):
                actor.setdefault('parameters', {})['cache-compatibility-source-dir'] = 'source'
    if case not in ('valid', 'no-external-provider', 'local-repo', 'remote-repo'):
        with pytest.raises(parser.DeploymentConfigError, match='service_window_seconds|requester_edge'):
            parser.load_deployment(write_config(root, config))
        return
    loaded = parser.load_deployment(write_config(root, config))
    assert loaded['network']['routes'] == []
    assert loaded['requester_edge']['node'] == 'b' and loaded['requester'] == {}


@pytest.mark.parametrize('fault', ['normal', 'exit-error', 'deadline', 'expired'])
def test_minindn_peer_service_window_has_finite_lifetime(ops, tmp_path, monkeypatch, fault):
    module = importlib.import_module('_spec217_ops.minindn')
    seconds = 120 if fault == 'deadline' else 10
    facility = module.MiniNdnFacility(dict(service_window_seconds=seconds, nodes=[]), tmp_path, {},
                                      time.monotonic() + 60)
    code = int(fault == 'exit-error')
    child = SimpleNamespace(returncode=code, poll=lambda: code)
    if fault == 'expired':
        times = iter([10, 21])
        monkeypatch.setattr(module.time, 'monotonic', lambda: next(times))
        child.poll = lambda: None
    edge = (child, dict(boot_id='boot1', requester_edge=dict(face_id=500)))
    window = tmp_path / 'service-window.json'
    if fault == 'normal':
        facility.serve_requester(tmp_path, lambda: None, edge)
        assert json.loads(window.read_text())['requester_edge']['face_id'] == 500
    else:
        with pytest.raises(module.cluster.ClusterError, match='MININDN_'):
            facility.serve_requester(tmp_path, lambda: None, edge)
        assert window.exists() == (fault != 'deadline')


def test_minindn_svs_session_store_belongs_to_deployment(ops, minindn_deployment, monkeypatch):
    parser, _ = ops
    cluster = importlib.import_module('_spec217_ops.cluster')
    base, config = minindn_deployment
    (base / 'trust-root-registry-v1.json').write_text('{}')
    for provider in config['actors']:
        if provider['kind'] == 'provider':
            recipients = provider['id'] + '-recipients.json'
            (base / recipients).write_text(json.dumps({provider['identity']: 'key.pem'}))
            provider.setdefault('parameters', {}).update({
                'grant-authority-public-key': 'key.pem', 'recipient-key-map': recipients})
    monkeypatch.setenv('NDNSF_CONFIG', '/etc/ndn/ndnsf.conf')
    frozen = parser.load_deployment(write_config(base, config))
    store = Path(frozen['storage']['state_root']) / frozen['deployment_id'] / 'ndnsf.conf'
    for boot in ('a', 'b'):
        directory = base / boot
        directory.mkdir()
        for actor in frozen['actors']:
            if actor['kind'] in ('provider', 'requester', 'artifact-authority'):
                _, env = cluster._native_launch(frozen, actor, directory,
                    dict(boot_id=boot * 32, configuration_sha256='e' * 64))
                assert Path(env['NDNSF_CONFIG']) == store


@pytest.mark.parametrize('mode', ['complete', 'missing-forwarding'])
def test_timed_allocation_snapshots_do_not_replace_pid_audit(allocation_facility, mode):
    config, module, args, scenario, events, children = allocation_facility
    scenario['mode'] = mode
    args.timing = True
    args.timeout = 12
    result = module.run_allocation(args, config)
    rows = [json.loads(line) for line in events.read_text().splitlines()]
    assert ['audit', 'forwarding-before'] in rows
    if mode == 'complete':
        assert result['execution'] == 'COMPLETE', result['failure']
        before = rows.index(['audit', 'forwarding-before'])
        assert before < rows.index(['role', 'requester']) < rows.index(['audit', 'forwarding-after'])
        node = config['nodes'][0]['id']
        assert module._private_json(args.deployment.parent / 'nodes' / node /
                                    ('host-audit-' + module.management_role_id('nfd', node) +
                                     '.json'))['status'] == 'OBSERVED'
    else:
        assert 'ALLOCATION_NETWORK_RECEIPT_MISSING' in result['failure']
        assert ['role', 'requester'] not in rows
    assert all(child.poll() is not None for child in children)


def test_slurm_nfd_report_uses_current_image_and_node_socket(node_container, monkeypatch):
    config, _, _, _, _ = node_container
    module = importlib.import_module('_spec217_ops.allocation')
    node = config['nodes'][0]
    node['nfd']['address'] = '127.0.0.1'
    config['platform'].update(kind='slurm-apptainer', apptainer='/bin/apptainer', sif='/candidate.sif')
    wire = b'<nfdStatus><faces/><fib/><rib/><cs/><strategyChoices/></nfdStatus>'

    def run(argv, **kwargs):
        assert argv[-5:] == ['/candidate.sif', '/opt/ndnsf-di/current/bin/nfdc',
                             'status', 'report', 'xml']
        assert 'NDN_CLIENT_TRANSPORT=unix://' + str(node['nfd']['socket']) in argv
        kwargs['stdout'].write(wire)

    monkeypatch.setattr(module, '_interface_report', lambda addr: dict(address=addr))
    monkeypatch.setattr(module.subprocess, 'run', run)
    assert module._forwarding_report(config, node, 10)['report'] == wire.decode()
    wire = b'<nfdStatus><faces/></nfdStatus>'
    with pytest.raises(module.cluster.ClusterError, match='INCOMPLETE'):
        module._forwarding_report(config, node, 10)


def test_minindn_egress_covers_ten_providers_plus_requester_and_repo(ops, minindn_deployment):
    parser, _ = ops
    base, raw = minindn_deployment
    leaves = ['b', 'repo'] + ['provider' + str(i) for i in range(10)]
    for host in leaves[1:]:
        node = copy.deepcopy(raw['nodes'][0])
        node.update(id=host, host=host)
        node['nfd']['socket'] = host + '.sock'
        raw['nodes'].append(node)
    topology = base / 'topology.conf'
    topology.write_text('[nodes]\na: _\n' + ''.join(h + ': _\n' for h in leaves) +
                        '[links]\n' + ''.join(h + ':a delay=0.05ms\n' for h in leaves))
    rows = [{'from': src, 'to': dst, 'mbps': 1000, 'delay_us': 50, 'queue_packets': 4096}
            for h in leaves for src, dst in ((h, 'a'), ('a', h))]
    raw['platform'].update(egress=rows, topology_sha256='sha256:' +
                           hashlib.sha256(topology.read_bytes()).hexdigest())
    assert len(parser.load_deployment(write_config(base, raw))['platform']['egress']) == 24
    rows[-1]['from'] = 'b'
    with pytest.raises(parser.DeploymentConfigError, match='unique direct link'):
        parser.load_deployment(write_config(base, raw))


@pytest.mark.parametrize('failure', ['early', 'request', 'final', 'read', 'timeout', 'shell'])
def test_minindn_failure_counters_preserve_original_error_and_completed_reads(
        ops, tmp_path, monkeypatch, failure):
    module = importlib.import_module('_spec217_ops.minindn')
    state = dict(failure='REQUESTER_EXIT:1')
    deadline = time.monotonic() - 1
    facility = module.MiniNdnFacility(dict(nodes=[]), tmp_path, state, deadline)
    facility.record['status'] = 'STARTED'
    facility.children = [({}, SimpleNamespace(poll=lambda: 1 if failure == 'shell' else None))]
    if failure != 'early':
        for file in ('egress-initial.json', 'forwarding-before.json'):
            (tmp_path / file).write_text('{}')
    if failure == 'final':
        (tmp_path / 'egress-final.json').write_text('saved')
    reads = []

    def read(folder, guard, phase):
        guard()
        reads.append(phase)
        if failure == 'read' and phase == 'final':
            raise OSError('counter unavailable')
        if failure == 'timeout':
            facility.deadline = deadline
            guard()

    monkeypatch.setattr(facility, 'shape', read)
    monkeypatch.setattr(facility, 'snapshot', read)
    facility.capture_failure(tmp_path)
    assert facility.deadline == deadline and state['failure'] == 'REQUESTER_EXIT:1'
    if failure in ('early', 'shell'):
        assert not reads
    elif failure == 'final':
        assert reads == ['after'] and (tmp_path / 'egress-final.json').read_text() == 'saved'
    elif failure == 'timeout':
        assert reads == ['final']
    else:
        assert reads == ['final', 'after']
    assert bool(facility.record.get('counter_errors')) == (failure in ('read', 'timeout', 'shell'))


def test_repo_probe_target_is_bound_to_the_deployed_repo_actor(ops, deployment):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = deployment
    provider = next(a for a in config['actors'] if a['kind'] == 'provider')
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({provider['identity']: 'key.pem'}))
    provider.setdefault('parameters', {}).update(
        {'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json'})
    frozen = module.load_deployment(write_config(root, config))
    provider = next(a for a in frozen['actors'] if a['kind'] == 'provider')
    repo = next(a for a in frozen['actors'] if a['kind'] == 'repo')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64, runtime_timing=True)
    argv, _ = cluster._native_launch(frozen, provider, root, state)
    assert argv[argv.index('--repo-probe-provider') + 1] == repo['identity']
    assert argv[argv.index('--repo-service') + 1] == frozen['network']['repo_service']
    assert '--experiment-repo-probe' not in argv
    frozen['actors'].remove(repo)
    argv, _ = cluster._native_launch(frozen, provider, root, state)
    assert '--repo-probe-provider' not in argv
    host = next(a for a in config['actors'] if a['kind'] == 'provider')
    host['parameters']['experiment-repo-probe'] = 'startup'
    with pytest.raises(ValueError, match='experiment-repo-probe'):
        module.load_deployment(write_config(root, config))


@pytest.mark.parametrize('mode', ['request-only', 'startup', 'periodic', 'disabled', False])
def test_minindn_repo_probe_schedule(ops, minindn_deployment, mode):
    module = importlib.import_module('_spec217_ops.deployment_config')
    cluster = importlib.import_module('_spec217_ops.cluster')
    root, config = minindn_deployment
    provider = next(a for a in config['actors'] if a['kind'] == 'provider')
    (root / 'trust-root-registry-v1.json').write_text('{}')
    (root / 'recipients.json').write_text(json.dumps({provider['identity']: 'key.pem'}))
    provider.setdefault('parameters', {}).update(
        {'grant-authority-public-key': 'key.pem', 'recipient-key-map': 'recipients.json',
         'experiment-repo-probe': mode})
    if mode in ('disabled', False):
        with pytest.raises(ValueError, match='experiment-repo-probe'):
            module.load_deployment(write_config(root, config))
        return
    frozen = module.load_deployment(write_config(root, config))
    provider = next(a for a in frozen['actors'] if a['kind'] == 'provider')
    repo = next(a for a in frozen['actors'] if a['kind'] == 'repo')
    state = dict(boot_id='a' * 32, configuration_sha256='b' * 64, runtime_timing=True)
    argv, _ = cluster._native_launch(frozen, provider, root, state)
    assert argv[argv.index('--experiment-repo-probe') + 1] == mode
    assert argv[argv.index('--repo-probe-provider') + 1] == repo['identity']
