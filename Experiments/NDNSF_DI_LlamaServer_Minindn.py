#!/usr/bin/env python3
"""Run installed native GGUF chat deployments and a matched local HTTP baseline."""

import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import runpy
import secrets
import struct
import subprocess
import sys
import time
from urllib import error, request

from native_deployment_entrypoint import run_deployment


REPO = Path(__file__).resolve().parents[1]
CHAT_ADAPTER = 'gguf-llama-chat'


def digest_file(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return 'sha256:' + digest.hexdigest()


def chat_payload(path, expected_name, limit):
    """Read the single byte tensor used by the native GGUF chat API."""
    with path.open('rb') as stream:
        data = stream.read(limit + 64)
    name = expected_name.encode()
    prefix = b'NDITB001' + struct.pack('<II', 1, len(name)) + name
    header_size = len(prefix) + struct.calcsize('<IIqQ')
    if not data.startswith(prefix) or len(data) < header_size:
        raise ValueError(f'invalid {expected_name} tensor: {path}')
    dtype, rank, extent, size = struct.unpack_from('<IIqQ', data, len(prefix))
    if dtype != 5 or rank != 1 or extent != size or not 0 < size <= limit or (
            len(data) != header_size + size):
        raise ValueError(f'invalid {expected_name} payload: {path}')
    return data[header_size:]


def baseline_material(folder, source_digest):
    manifest = json.loads((folder / 'cache-identity.json').read_bytes())
    canonical = json.dumps(manifest, sort_keys=True, separators=(',', ':')).encode()
    if manifest.get('schema') != 'ndnsf-di-gguf-folder-v1' or (
            'sha256:' + hashlib.sha256(canonical).hexdigest() != source_digest):
        raise ValueError('local GGUF manifest differs from the deployment model')
    shards = []
    for row in manifest['shards']:
        if Path(row['file']).name != row['file']:
            raise ValueError('invalid GGUF shard name')
        path = folder / row['file']
        if path.stat().st_size != row['bytes'] or digest_file(path) != row['digest']:
            raise ValueError(f'local GGUF shard differs from the deployment model: {path}')
        shards.append(path)
    return shards[0]


@contextmanager
def local_llama(runtime, model, alias, port, timeout, log_path):
    key = secrets.token_hex(32)
    args = [runtime['executable'], '-m', str(model), '--alias', alias,
            '--host', '127.0.0.1', '--port', str(port), '--n-gpu-layers', '0',
            '--ctx-size', str(runtime['context_tokens']), '--threads', '1',
            '--threads-batch', '1', '--parallel', '1']
    environment = {k: os.environ[k] for k in ('PATH', 'LD_LIBRARY_PATH', 'LANG')
                   if k in os.environ}
    environment['LLAMA_API_KEY'] = key

    def post(route, body, budget):
        req = request.Request(f'http://127.0.0.1:{port}{route}', data=body,
                              headers={'Content-Type': 'application/json',
                                       'Authorization': 'Bearer ' + key})
        start = time.monotonic()
        with request.urlopen(req, timeout=budget) as response:
            payload = response.read((8 << 20) + 1)
        if len(payload) > 8 << 20:
            raise ValueError('local llama-server response exceeds the native bound')
        return payload, 1000 * (time.monotonic() - start)

    with log_path.open('wb') as log:
        proc = subprocess.Popen(args, env=environment, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + timeout
            while True:
                try:
                    post('/tokenize', b'{"content":""}', 1)
                    break
                except (error.URLError, TimeoutError):
                    if proc.poll() is not None or time.monotonic() >= deadline:
                        raise RuntimeError(f'local llama-server did not become ready: {log_path}')
                    time.sleep(0.1)
            yield lambda body: post('/v1/chat/completions', body, timeout)
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)


def answer(payload):
    response = json.loads(payload)
    if response.get('error') or not response.get('choices'):
        raise ValueError('llama-server did not return a complete chat result')
    return [(row['message']['content'], row.get('finish_reason'))
            for row in response['choices']]


def benchmark(argv):
    from ndnsf_di_launcher import _bind_package_root
    _bind_package_root()
    from ndnsf_distributed_inference.ops.cluster import _locator
    from ndnsf_distributed_inference.ops.deployment_config import load_deployment

    parser = argparse.ArgumentParser(description='Compare native GGUF chat with local llama-server.')
    parser.add_argument('--deployment', required=True, type=Path)
    parser.add_argument('--baseline-folder', type=Path, help='pinned GGUF folder for the local oracle')
    parser.add_argument('--results-dir', required=True, type=Path)
    parser.add_argument('--local-baseline-port', type=int, default=18182)
    parser.add_argument('--timeout', type=float, default=180)
    args = parser.parse_args(argv)
    config = load_deployment(args.deployment)
    requester = config['requester']
    catalog = requester['catalog']
    if config['platform']['kind'] != 'minindn' or catalog['model']['adapter']['name'] != CHAT_ADAPTER:
        parser.error('the baseline requires a native GGUF chat MiniNDN deployment')
    baseline_folder = args.baseline_folder or catalog['source'].get('gguf_folder')
    if not baseline_folder:
        parser.error('stored mode requires --baseline-folder for the independent local oracle')
    if not 1 <= args.local_baseline_port <= 65535 or not 0 < args.timeout < float('inf'):
        parser.error('expected a valid local port and a positive finite timeout')
    turns = requester.get('turns', [])
    if not turns:
        parser.error('the baseline requires at least one full request')
    bodies = [chat_payload(Path(turn['input_file']), 'chat_request', 1 << 20) for turn in turns]
    model = baseline_material(Path(baseline_folder).resolve(), catalog['source']['digest'])
    providers = [actor for actor in config['actors'] if actor['kind'] == 'provider']
    profiles = [json.loads(Path(actor['parameters']['gguf-chat-runtime-config']).read_bytes())
                for actor in providers]
    runtime = profiles[0]
    if any((row['executable_digest'], row['context_tokens']) !=
           (runtime['executable_digest'], runtime['context_tokens']) for row in profiles):
        raise ValueError('providers use different llama-server artifacts or context settings')
    if digest_file(Path(runtime['executable'])) != runtime['executable_digest']:
        raise ValueError('local llama-server executable differs from the deployment runtime')
    args.results_dir.mkdir(mode=0o700)
    status = run_deployment(['run', '--deployment', str(args.deployment), '--timeout',
                             str(args.timeout)], required_adapter=CHAT_ADAPTER)
    if status:
        return status
    _, root = _locator(args.deployment)
    state = json.loads((root / 'state.json').read_bytes())
    evidence = Path(state['evidence_root'])
    statistics = [json.loads(line) for line in
                  (evidence / 'requester-statistics.jsonl').read_text().splitlines()]
    request_rows = [row for row in statistics if row['type'] in ('request', 'workload-request')]
    requests = {row['requestIndex']: row for row in request_rows}
    if len(request_rows) != len(turns) or set(requests) != set(range(1, len(turns) + 1)) or (
            any(not row['responseStatus'] for row in request_rows)):
        raise RuntimeError('native deployment did not deliver every full request')
    rows = []
    with local_llama(runtime, model, catalog['model']['model_name'], args.local_baseline_port,
                     args.timeout, args.results_dir / 'llama-local.log') as infer:
        for index, (turn, payload) in enumerate(zip(turns, bodies), 1):
            if chat_payload(Path(turn['input_file']), 'chat_request', 1 << 20) != payload:
                raise RuntimeError('request input changed during the benchmark')
            local, elapsed = infer(payload)
            native = chat_payload(Path(turn['output_file']), 'chat_response', 8 << 20)
            rows.append({'request_index': index, 'native_ms': requests[index]['elapsedMs'],
                         'local_ms': elapsed, 'output_match': answer(native) == answer(local)})
    matches = all(row['output_match'] for row in rows)
    summary = {'matched': matches, 'deployment': str(args.deployment.resolve()),
               'evidence': str(evidence), 'model_digest': catalog['source']['digest'],
               'executable_digest': runtime['executable_digest'], 'requests': rows}
    (args.results_dir / 'llama-real-benchmark-summary.json').write_text(
        json.dumps(summary, indent=2) + '\n')
    if not matches:
        raise RuntimeError('native and local llama-server answers differ')
    print('LLAMA_SERVER_REAL_MININDN_OK', args.results_dir)
    return 0


def main(argv):
    if argv[:1] == ['native-toy']:
        fixture = REPO / 'tests/minindn/run-spec236-llama-chat.py'
        return runpy.run_path(str(fixture))['main'](argv[1:])
    if argv[:1] == ['benchmark']:
        return benchmark(argv[1:])
    return run_deployment(argv, required_adapter=CHAT_ADAPTER)


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
