"""Exercise allocation identity checks without reserving a GPU."""

import importlib.util
import json
from pathlib import Path
import subprocess
import sys

import pytest


ROOT = Path(__file__).resolve().parents[3]
RUNNER = ROOT / 'Experiments/TigerCluster/jobs/spec236/run-mps-batch.py'
GPU = 'GPU-3817b247-1531-4f8e-a19d-5bf2597d43df'


@pytest.fixture
def runner(monkeypatch):
    monkeypatch.syspath_prepend(str(ROOT / 'NDNSF-DistributedInference'))
    spec = importlib.util.spec_from_file_location('spec236_mps_batch', RUNNER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


@pytest.mark.parametrize('selector', ['6', 'GPU-11111111-1111-1111-1111-111111111111'])
def test_probe_uses_cuda_uuid_and_retains_the_native_receipt(
        runner, monkeypatch, tmp_path, selector):
    monkeypatch.setenv('SLURM_JOB_ID', '42')
    env = {'SLURM_JOB_ID': '42', 'SLURM_JOB_GPUS': selector, 'CUDA_VISIBLE_DEVICES': '0'}
    manifest = tmp_path / 'release.json'
    manifest.write_text('{}')
    config = {
        'nodes': [{'id': 'tiger', 'host': 'itiger08', 'cpus': 16}],
        'release': {'manifest': str(manifest)},
    }
    calls = []

    def observe(command, **kwargs):
        calls.append(command)
        if command[0] == 'srun':
            assert command.count('--gpus-per-node=1') == 1
            assert '--gres=none' not in command
            assert command[command.index('-m') + 1] == 'ndnsf_distributed_inference.ops.container'
            assert command[-4:] == ['--management', 'gpu-probe', '--node', 'tiger']

            def value(flag):
                return command[command.index(flag) + 1]

            return json.dumps({
                'schema': 'ndnsf-di-gpu-probe-v1', 'event': 'NDNSF_DI_GPU_PROBE',
                'boot_id': value('--boot-id'), 'configuration_sha256': value('--configuration-sha256'),
                'release_sha256': value('--release-sha256'), 'role_id': 'gpu-probe.tiger',
                'job_id': '42', 'device_order': 'PCI_BUS_ID', 'visibility': '0',
                'step_id': '3', 'host': 'itiger08', 'step_gpus': selector,
                'visible_uuids': [GPU], 'inventory': [{'physical_id': '2', 'uuid': GPU}],
            })
        assert command == ['nvidia-smi', '-i', GPU, '--query-gpu=uuid,name,memory.free',
                           '--format=csv,noheader,nounits']
        return f'{GPU}, NVIDIA RTX 5000 Ada Generation, 31700\n'

    monkeypatch.setattr(runner, 'call', observe)
    evidence = tmp_path / 'probe'
    if selector.isdecimal():
        receipt, free = runner.probe_device(config, evidence, env, 120)
        assert receipt['devices'] == [{'physical_id': '2', 'uuid': GPU}]
        assert free == 31700 and len(calls) == 2
    else:
        with pytest.raises(RuntimeError, match='SLURM_JOB_GPUS UUID'):
            runner.probe_device(config, evidence, env, 120)
        assert len(calls) == 1
    assert json.loads((evidence / 'gpu-probe.log').read_text())['visible_uuids'] == [GPU]


def test_failed_command_reports_captured_output(runner):
    with pytest.raises(RuntimeError, match='exited 2: query field not supported'):
        runner.call([sys.executable, '-c', "print('query field not supported'); raise SystemExit(2)"])


def test_frozen_round_binds_requester_and_oracle_to_reviewed_turn_files(runner, tmp_path):
    input_file = tmp_path / 'input.bin'
    input_file.write_bytes(b'\x02\x03')
    options_file = tmp_path / 'options.json'
    options_file.write_text('{"maxNewTokens":2}')
    manifest = tmp_path / 'release.json'
    manifest.write_text('{}')
    turn = {'input_file': str(input_file), 'options_file': str(options_file)}
    reviewed = [{key: runner.file_digest(Path(value)) for key, value in turn.items()}]

    def config():
        return {'release': {'manifest': str(manifest)}, 'requester': {'turns': [dict(turn)]}}

    snapshot = runner.freeze_deployment(config(), tmp_path / 'admitted', 20, reviewed)
    frozen_turn, = json.loads(snapshot.deployment.read_text())['requester']['turns']
    options_file.write_text('{"maxNewTokens":9}')
    assert Path(frozen_turn['input_file']).read_bytes() == b'\x02\x03'
    assert json.loads(Path(frozen_turn['options_file']).read_text())['maxNewTokens'] == 2

    rejected = tmp_path / 'rejected'
    with pytest.raises(RuntimeError, match='turn 1 options_file changed after the preflight'):
        runner.freeze_deployment(config(), rejected, 20, reviewed)
    assert not (rejected / 'configuration.json').exists()


def test_missing_mps_binary_records_failure_and_cleans_private_scratch(
        runner, monkeypatch, tmp_path):
    from ndnsf_distributed_inference.ops import deployment_config

    attempt = tmp_path / 'job-42'
    attempt.mkdir()
    scratch = tmp_path / 'mps-pipe'
    scratch.mkdir()
    monkeypatch.setattr(runner.tempfile, 'mkdtemp', lambda **kwargs: str(scratch))
    monkeypatch.setattr(deployment_config, 'load_deployment', lambda path: {})
    monkeypatch.setattr(runner, 'call',
                        lambda command: '/dev/fake /42 /tmp' if command[0] == 'findmnt' else '')
    monkeypatch.setattr(runner, 'probe_device',
                        lambda *args: ({'devices': [{'uuid': GPU}]}, 31700))

    def missing_daemon(command, **kwargs):
        assert command == ['nvidia-cuda-mps-control', '-f']
        raise FileNotFoundError('nvidia-cuda-mps-control is unavailable')

    monkeypatch.setattr(runner.subprocess, 'Popen', missing_daemon)
    with pytest.raises(FileNotFoundError, match='nvidia-cuda-mps-control is unavailable'):
        runner.run_attempt([tmp_path / 'profile.json'], [{'actors': []}], {}, attempt,
                           '42', {}, 20, 900)
    assert json.loads((attempt / 'batch-result.json').read_text()) == {
        'job': '42',
        'firstFailure': 'nvidia-cuda-mps-control is unavailable',
        'cleanupFailure': None,
    }
    assert not scratch.exists()
    assert (attempt / 'mps-logs').is_dir()


@pytest.mark.parametrize('invalid', ['3.json', 'publish.json'])
def test_preflight_rejects_invalid_deployment_before_review(runner, monkeypatch, tmp_path, invalid):
    from ndnsf_distributed_inference.ops import deployment_config

    profiles = [tmp_path / f'{count}.json' for count in (2, 3, 4)]
    review = tmp_path / 'review.json'
    args = [str(RUNNER), 'check', *map(str, profiles), '--review', str(review)]
    if invalid == 'publish.json':
        profiles.append(tmp_path / invalid)
        args += ['--model-path', 'repo', '--publish-profile', str(profiles[-1])]
    for path in profiles:
        path.write_text('{"schema":"invalid"}')
    validate = deployment_config.load_deployment
    checked = []

    def admit_prior_profiles(path):
        checked.append(path)
        if path.name == invalid:
            return validate(path)
        return {}

    monkeypatch.setattr(deployment_config, 'load_deployment', admit_prior_profiles)
    monkeypatch.setattr(sys, 'argv', args)
    previous = runner.os.umask(0o077)
    try:
        with pytest.raises(deployment_config.DeploymentConfigError):
            runner.main()
    finally:
        runner.os.umask(previous)
    assert checked == profiles[:profiles.index(tmp_path / invalid) + 1]
    assert not review.exists()
