"""Check Wan preparation at its local and Slurm entry points."""

import importlib.util
import inspect
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
MODULE = REPO / "tests/minindn/prepare-wan-video-run.py"


def load_module():
    spec = importlib.util.spec_from_file_location("_wan_prepare_entry", MODULE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_prepare_call_binding_matches_main(tmp_path, monkeypatch):
    module = load_module()
    output = tmp_path / 'output'
    prefix = tmp_path / 'prefix'
    workload = tmp_path / 'workload.json'
    signature = inspect.signature(module.prepare)
    calls = []

    def prepare(*args, **kwargs):
        bound = signature.bind(*args, **kwargs)
        calls.append(bound.arguments)
        return output / 'deployment.json'

    monkeypatch.setattr(module, 'prepare', prepare)
    monkeypatch.setattr(module.sys, 'argv', [
        str(MODULE), '--output', str(output), '--prefix', str(prefix),
        '--checkpoint-workload', str(workload), '--local-model-cache',
        '--mode', 'pp', '--child-timeout-ms', '3600000',
        '--generation-timeout-ms', '86400000',
    ])
    module.main()
    assert len(calls) == 1
    assert calls[0]['root'] == output
    assert calls[0]['prefix'] == prefix
    assert calls[0]['checkpoint_workload'] == workload
    assert calls[0]['local_model_cache'] is True
    assert calls[0]['slurm_placement'] is None
    assert calls[0]['child_timeout_ms'] == 3600000
    assert calls[0]['generation_timeout_ms'] == 86400000


def test_wan_ledger_requires_device_probe_only_for_local_gpu(tmp_path):
    module = load_module()
    for relative in (
        'bin/App_ServiceController', 'bin/DI_NativeArtifactAuthority', 'bin/DI_NativeRequester',
        'bin/di-native-provider', 'bin/ndnsf-identity-check',
        'libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker',
        'lib/libndn-service-framework.so', 'lib/libndnsf-distributed-inference.so',
    ):
        path = tmp_path / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('installed fixture')

    def digest(path):
        return path.name

    device_query = tmp_path / 'libexec/ndnsf-di/ndnsf-di-device-query'
    cpu_ledger = module.installed_ledger(tmp_path, digest, False, True)
    assert str(device_query) not in cpu_ledger['files']
    with pytest.raises(FileNotFoundError, match='ndnsf-di-device-query'):
        module.installed_ledger(tmp_path, digest, False, True, require_device_query=True)
    device_query.touch()
    gpu_ledger = module.installed_ledger(tmp_path, digest, False, True, require_device_query=True)
    assert gpu_ledger['files'][str(device_query)]['installed']['sha256'] == device_query.name


@pytest.mark.parametrize('separate_image_tmp', [False, True])
def test_slurm_wan_preparation_uses_shared_image_launcher(
        tmp_path, monkeypatch, separate_image_tmp):
    module = load_module()
    placement = {
        'platform': {'apptainer': '/usr/bin/apptainer', 'sif': '/fixture/runtime.sif'},
        'release': {'prefix': '/opt/ndnsf-di/current'},
    }
    image_workdir = tmp_path / 'image-work'
    image_workdir.mkdir()
    monkeypatch.setenv('TMPDIR', str(image_workdir))
    apptainer_tmp = image_workdir
    monkeypatch.delenv('APPTAINER_TMPDIR', raising=False)
    if separate_image_tmp:
        apptainer_tmp = tmp_path / 'apptainer-tmp'
        apptainer_tmp.mkdir()
        monkeypatch.setenv('APPTAINER_TMPDIR', str(apptainer_tmp))
    monkeypatch.setenv('APPTAINER_DISABLE_CACHE', 'true')
    native_app = '/opt/ndnsf-di/current/bin/write-wan-video-fixture'
    checked = []
    run_path = module.runpy.run_path

    def fake_preflight(actual_placement, resources, env):
        assert actual_placement == placement
        assert env['TMPDIR'] == str(image_workdir)
        checked.append(resources)

    def load(path):
        resources = run_path(path)
        if Path(path).name == 'prepare-native-deployment.py':
            resources['check_slurm_image_inputs'] = fake_preflight
        return resources

    class FixtureCommandReached(Exception):
        pass

    def run(command, *, check, timeout):
        assert checked == [REPO / 'Experiments']
        assert check and timeout == 120
        assert command[command.index('--workdir') + 1] == str(image_workdir)
        assert 'TMPDIR=' + str(image_workdir) in command
        assert 'APPTAINER_TMPDIR=' + str(apptainer_tmp) in command
        assert 'APPTAINER_DISABLE_CACHE=true' in command
        assert command[command.index('/fixture/runtime.sif') + 1] == native_app
        raise FixtureCommandReached

    monkeypatch.setattr(module.runpy, 'run_path', load)
    monkeypatch.setattr(module.subprocess, 'run', run)
    with pytest.raises(FixtureCommandReached):
        module.prepare(tmp_path / 'output', None, None, 'single', '/spec271/wan22',
                       4096, 0, False, local_model_cache=True, slurm_placement=placement)


@pytest.mark.parametrize("checkpoint,wire,override,expected", [
    (True, False, None, 3600000),
    (True, False, 210000, 210000),
    (False, True, None, 900000),
    (False, False, None, 180000),
    (False, False, 45000, 45000),
])
def test_wan_child_budget_reaches_each_provider(monkeypatch, checkpoint, wire, override, expected):
    monkeypatch.delenv('NDNSF_DI_MAX_GRANT_TTL_MS', raising=False)
    actors = [{'kind': kind, 'parameters': {}} for kind in ('provider', 'requester', 'provider')]
    request = {}
    load_module().bind_child_timeout(request, actors, override, checkpoint, wire)
    assert request['timeout_ms'] == expected
    for actor in actors:
        if actor['kind'] == 'provider':
            assert actor['parameters']['admission-lease-ttl-ms'] == expected
        else:
            assert actor['parameters'] == {}
