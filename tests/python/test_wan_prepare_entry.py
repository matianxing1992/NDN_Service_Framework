"""Check Wan preparation at its local and Slurm entry points."""

import importlib.util
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
MODULE = REPO / "tests/minindn/prepare-wan-video-run.py"


def load_module():
    spec = importlib.util.spec_from_file_location("_wan_prepare_entry", MODULE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_prepare_call_binding_matches_main():
    module = load_module()
    positional = [
        Path("/tmp/ndnsf-di-unit-output/root"),
        Path("/tmp/ndnsf-di-unit-output/prefix"),
        None,
        "pp",
        "/spec271/wan22",
        4096,
        0,
        False,
        False,
        None,
        False,
        Path("/tmp/ndnsf-di-unit-output/workload.json"),
        True,
        None,
        None,
        False,
        False,
    ]
    try:
        module.prepare(*positional, child_timeout_ms=3600000, generation_timeout_ms=86400000)
    except (OSError, ValueError, KeyError, RuntimeError):
        pass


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
