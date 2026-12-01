"""Host diagnostic guards only; fake modules do not qualify tensor arithmetic or CUDA."""

import importlib.util
from math import prod
from pathlib import Path
import sys
import types

import pytest


@pytest.fixture
def diagnostics(monkeypatch):
    torch = types.ModuleType('torch')
    torch.float32 = 'fixture-float32'
    torch.nn = types.SimpleNamespace(functional=types.SimpleNamespace(linear=object()))
    torch.matmul = lambda *args: pytest.fail('guard unexpectedly reached tensor arithmetic')
    tokenizers = types.ModuleType('tokenizers')
    tokenizers.Tokenizer = object
    for name, module in [('torch', torch), ('numpy', types.ModuleType('numpy')),
                         ('tokenizers', tokenizers)]:
        monkeypatch.setitem(sys.modules, name, module)
    path = Path(__file__).resolve().parents[2] / 'Experiments/prepare-wan22-video-reference.py'
    spec = importlib.util.spec_from_file_location('wan_reference_diagnostics', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module, torch


@pytest.mark.parametrize('flag', ['--dit-fp64-diagnostic', '--dit-unfused-linear-diagnostic'])
@pytest.mark.parametrize('device,clip', [('cpu', True), ('cuda', False)])
def test_arithmetic_diagnostic_rejects_missing_cuda_or_actual_inputs(
        diagnostics, monkeypatch, flag, device, clip):
    module, _ = diagnostics
    args = ['reference', '--asset-root', 'unused', '--workload', 'unused',
            '--initial-latent', 'unused', '--initial-receipt', 'unused',
            '--output', 'unused', '--device', device, flag]
    if clip:
        args += ['--native-clip', 'unused']
    monkeypatch.setattr(sys, 'argv', args)
    with pytest.raises(SystemExit) as error:
        module.main()
    assert error.value.code == 2


def test_diagnostic_modes_cannot_be_combined(diagnostics, monkeypatch):
    module, _ = diagnostics
    monkeypatch.setattr(sys, 'argv', [
        'reference', '--asset-root', 'unused', '--workload', 'unused',
        '--initial-latent', 'unused', '--initial-receipt', 'unused',
        '--output', 'unused', '--device', 'cuda', '--native-clip', 'unused',
        '--dit-fp64-diagnostic', '--dit-unfused-linear-diagnostic'])
    with pytest.raises(SystemExit) as error:
        module.main()
    assert error.value.code == 2


@pytest.mark.parametrize('flag', [None, '--dit-fp64-diagnostic',
                                '--dit-unfused-linear-diagnostic'])
def test_valid_cli_modes_reach_device_setup_before_loading_files(
        diagnostics, monkeypatch, tmp_path, flag):
    module, torch = diagnostics

    def stop_before_execution(*args):
        raise RuntimeError('fixture stops before device setup or model loading')

    torch.device = stop_before_execution
    args = ['reference', '--asset-root', 'unused', '--workload', 'unused',
            '--initial-latent', 'unused', '--initial-receipt', 'unused',
            '--output', str(tmp_path / 'output'), '--device', 'cuda',
            '--native-clip', 'unused']
    if flag:
        args.append(flag)
    monkeypatch.setattr(sys, 'argv', args)
    with pytest.raises(RuntimeError, match='fixture stops before device setup'):
        module.main()


@pytest.mark.parametrize('height,width,accepted', [(22, 40, True), (24, 40, False)])
def test_reference_workload_profile(diagnostics, monkeypatch, tmp_path, height, width, accepted):
    module, torch = diagnostics
    torch.device = str
    module.np.prod = prod
    workload = tmp_path / 'workload.json'
    workload.touch()
    tokens = 7 * (height // 2) * (width // 2)
    generation = dict(latent_shape=[48, 7, height, width], steps=1, shift=5, guidance=5,
                      vae_spatial_stride=16, text_width=4096, frames_per_second=24,
                      tokenizer={'slots': 512}, seed=0, padded_video_tokens=(tokens + 127) // 128 * 128)

    def read_input(path):
        if path == workload:
            return dict(schema='ndnsf-di-wan-checkpoint-workload-v1', generation=generation)
        raise RuntimeError('fixture reached the initial latent receipt')

    monkeypatch.setattr(module, 'read_json', read_input)
    monkeypatch.setattr(sys, 'argv', [
        'reference', '--asset-root', 'unused', '--workload', str(workload),
        '--initial-latent', 'unused', '--initial-receipt', 'initial.json',
        '--output', str(tmp_path / 'output')])
    if accepted:
        with pytest.raises(RuntimeError, match='fixture reached the initial latent receipt'):
            module.main()
    else:
        with pytest.raises(ValueError, match='bounded Wan2.2 reference profile'):
            module.main()


def test_unfused_diagnostic_restores_linear_after_arithmetic_failure(diagnostics):
    module, torch = diagnostics
    original = torch.nn.functional.linear

    def fail(*args):
        raise RuntimeError('fixture arithmetic failure')

    torch.matmul = fail
    tensor = types.SimpleNamespace(dtype=torch.float32, transpose=lambda *args: object())
    with pytest.raises(RuntimeError, match='fixture arithmetic failure'):
        with module.unfused_dit_diagnostic():
            torch.nn.functional.linear(tensor, tensor)
    assert torch.nn.functional.linear is original


def test_unfused_diagnostic_rejects_lower_precision_before_arithmetic(diagnostics):
    module, torch = diagnostics
    original = torch.nn.functional.linear
    tensor = types.SimpleNamespace(dtype='fixture-float16')
    with pytest.raises(ValueError, match='requires FP32'):
        with module.unfused_dit_diagnostic():
            torch.nn.functional.linear(tensor, tensor)
    assert torch.nn.functional.linear is original
