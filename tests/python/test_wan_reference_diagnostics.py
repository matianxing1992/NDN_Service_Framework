"""Host diagnostic guards only; fake modules do not qualify tensor arithmetic or CUDA."""

import hashlib
import importlib.util
import json
from math import prod
from pathlib import Path
import struct
import subprocess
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


@pytest.mark.parametrize('valid_binding', [True, False])
def test_vae_replay_binds_the_recorded_decoder_input(tmp_path, valid_binding):
    def digest(data):
        return 'sha256:' + hashlib.sha256(data).hexdigest()

    def bundle(name, shape, raw):
        return (b'NDITB001' + struct.pack('<II', 1, len(name)) + name +
                struct.pack('<II5qQ', 1, len(shape), *shape, len(raw)) + raw)

    latent_shape = [1, 1, 1, 1, 1]
    rgb_shape = [1, 3, 1, 1, 1]
    latent = struct.pack('<f', 0.5)
    rgb = struct.pack('<3f', 0.25, 0.5, 0.75)
    children = ['text/positive', 'text/negative', 'denoise/0/positive', 'denoise/0/negative', 'decode']
    manifest = dict(schema='ndnsf-di-wan-rgb24-v1', frames=1, height=1, width=1,
                    children=[dict(phase=phase) for phase in children], fixture_trace=[])
    manifest['children'][-1].update(
        request_id='decode-request', plan_digest='fixture-plan',
        input_digest=digest(bundle(b'latent-clip', latent_shape, latent)) if valid_binding else 'wrong')
    reference = dict(generation=dict(steps=1, latent_shape=latent_shape[1:]),
                     absolute_tolerance=0, relative_tolerance=0, tensors=[])
    for phase in children[:-1]:
        manifest['fixture_trace'].append(dict(phase=phase))
        reference['tensors'].append(dict(phase=phase))
    for i, (phase, name, shape, raw) in enumerate([
            ('latent/0', b'latent', latent_shape, latent), ('decode', b'rgb', rgb_shape, rgb)], 4):
        wire = bundle(name, shape, raw)
        filename = f'trace-{i}.bundle'
        (tmp_path / filename).write_bytes(wire)
        trace = dict(phase=phase, digest=digest(wire), file=filename)
        if phase == 'decode':
            trace.update(request_id='decode-request', plan_digest='fixture-plan')
        manifest['fixture_trace'].append(trace)
        reference['tensors'].append(dict(phase=phase, name=name.decode(), shape=shape, dtype='float32',
                                         digest=digest(raw), file=f'{i}.f32'))
    manifest_wire = json.dumps(manifest).encode()
    (tmp_path / 'manifest.json').write_bytes(manifest_wire)
    (tmp_path / '5.f32').write_bytes(rgb)
    reference['native_clip_manifest_digest'] = digest(manifest_wire)
    reference_file = tmp_path / 'reference.json'
    reference_file.write_text(json.dumps(reference))
    graph_dir = tmp_path / 'source'
    graph_dir.mkdir()
    graph = b'fixture ONNX graph bytes'
    (graph_dir / 'model.onnx').write_bytes(graph)
    catalog = graph_dir / 'catalog.json'
    catalog.write_text(json.dumps({'source': dict(file='model.onnx', digest=digest(graph),
                            bytes=len(graph), initializer_digest='fixture', initializer_bytes=1)}))
    output = tmp_path / 'out'
    script = Path(__file__).resolve().parents[2] / 'Experiments/prepare-wan22-checkpoint-replay.py'
    result = subprocess.run([sys.executable, str(script), '--native-clip', str(tmp_path),
                             '--reference', str(reference_file), '--catalog', str(catalog),
                             '--phase', 'decode', '--model-file', '/fixture/model.onnx',
                             '--output', str(output)], capture_output=True, text=True, timeout=5)
    if not valid_binding:
        assert result.returncode == 1 and 'differ from native child commitment' in result.stderr
        assert not output.exists()
        return
    assert result.returncode == 0, result.stderr
    config = json.loads((output / 'decode.json').read_bytes())
    assert config['inputs'][0]['name'] == 'latent-clip' and config['reference']['name'] == 'rgb'
    assert (output / 'latent-clip.raw').read_bytes() == latent
    assert (output / 'decode-reference.raw').read_bytes() == rgb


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
