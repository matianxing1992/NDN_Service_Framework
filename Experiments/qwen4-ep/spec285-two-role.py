#!/usr/bin/env python3
"""Spec 285 true two-role EP-2 over direct AF_UNIX NDN transport.

Launches a main-role Strata process (GPU 0, peer-computes), a remote-role
Strata process (GPU 1, computes its expert partition) and the NDNSF probe
(which carries the NDN exchange between the two ServiceProviders over a direct
AF_UNIX socketpair, without NFD).  The probe bridges the main process's
dispatch/return streams and the remote process's dispatch/result streams.
"""
import json
import os
import pathlib
import socket
import subprocess
import sys
import time

BASE_CONFIG = pathlib.Path('/home/featurize/ndnsf-qwen4-local/spec285-run/ep-config-two-role.json')
PROBE = pathlib.Path('/home/featurize/NDN/NDNSF/build/exact-tensor-transport')
BENCH = pathlib.Path('/home/featurize/NDN/NDNSF/Experiments/qwen4-ep/benchmark.py')
OUTPUT = pathlib.Path(sys.argv[1])
ROUNDS = sys.argv[2] if len(sys.argv) > 2 else '1'
LAYER = sys.argv[3] if len(sys.argv) > 3 else '18'
REMOTE_SLOTS = sys.argv[4] if len(sys.argv) > 4 else '64'
MANIFEST = sys.argv[5] if len(sys.argv) > 5 else '1'

OUTPUT.mkdir(parents=True, exist_ok=True)
config = json.loads(BASE_CONFIG.read_text())
base_args = list(config['arguments'])
base_env = dict(config['environment'])

spec_override = os.environ.get('SPEC285_SPEC')
def with_spec(args):
    out = list(args)
    for i, value in enumerate(out):
        if value == '--spec' and i + 1 < len(out) and spec_override is not None:
            out[i + 1] = spec_override
    return out
main_args = with_spec(base_args) + ['--ple-io', 'direct', '--expert-partition', '0/2']
if os.environ.get('SPEC285_NO_TOKEN_GRAPH'):
    main_args.append('--no-token-graph')
if os.environ.get('SPEC285_DUMP_LAYERS'):
    main_args += ['--dump-layers', os.environ['SPEC285_DUMP_LAYERS']]
cache_override = os.environ.get('SPEC285_MAIN_CACHE')
if cache_override:
    for i, value in enumerate(main_args):
        if value == '--expert-cache' and i + 1 < len(main_args):
            main_args[i + 1] = cache_override
main_env = dict(base_env,
                STRATA_NDNSF_EP_BLOCK='1',
                STRATA_NDNSF_EP_PEER_COMPUTES='1',
                STRATA_NDNSF_EP_PARTITION='0/2',
                STRATA_NDNSF_EP_DIAG='1')
_NO_ADMISSION = os.environ.get('STRATA_NDNSF_EP_NO_ADMISSION', '1') != '0'
if _NO_ADMISSION:
    main_env['STRATA_NDNSF_EP_NO_ADMISSION'] = '1'
for oracle_key in ('NDNSF_MOE_ORACLE_DIR', 'NDNSF_MOE_ORACLE_LAYER'):
    if oracle_key in os.environ:
        main_env[oracle_key] = os.environ[oracle_key]
if 'STRATA_SINGLE_GROUP' in os.environ: main_env['STRATA_SINGLE_GROUP'] = os.environ['STRATA_SINGLE_GROUP']
if 'STRATA_NDNSF_EP_TRUE_EP' in os.environ: main_env['STRATA_NDNSF_EP_TRUE_EP'] = os.environ['STRATA_NDNSF_EP_TRUE_EP']
if 'STRATA_NDNSF_EP_NO_ADMISSION' in os.environ: main_env['STRATA_NDNSF_EP_NO_ADMISSION'] = os.environ['STRATA_NDNSF_EP_NO_ADMISSION']
if 'STRATA_QFUSE' in os.environ: main_env['STRATA_QFUSE'] = os.environ['STRATA_QFUSE']
if 'NDNSF_MOE_REDO_Q8' in os.environ: main_env['NDNSF_MOE_REDO_Q8'] = os.environ['NDNSF_MOE_REDO_Q8']
if 'NDNSF_MOE_DUMP_HELPER_Q8' in os.environ: main_env['NDNSF_MOE_DUMP_HELPER_Q8'] = os.environ['NDNSF_MOE_DUMP_HELPER_Q8']
if 'NDNSF_MOE_DIAG' in os.environ: main_env['NDNSF_MOE_DIAG'] = os.environ['NDNSF_MOE_DIAG']
if 'NDNSF_MOE_DUMP_LAYER' in os.environ: main_env['NDNSF_MOE_DUMP_LAYER'] = os.environ['NDNSF_MOE_DUMP_LAYER']
if 'NDNSF_MOE_DUMP_PARTS' in os.environ: main_env['NDNSF_MOE_DUMP_PARTS'] = os.environ['NDNSF_MOE_DUMP_PARTS']
if 'STRATA_DIAG_ALLOW_SERVE' in os.environ:
    main_env['STRATA_DIAG_ALLOW_SERVE'] = os.environ['STRATA_DIAG_ALLOW_SERVE']
if 'NDNSF_MOE_FULL_SYNC' in os.environ: main_env['NDNSF_MOE_FULL_SYNC'] = os.environ['NDNSF_MOE_FULL_SYNC']
main_config = dict(config)
main_config['arguments'] = main_args
main_config['environment'] = main_env
main_config_path = OUTPUT / 'main-config.json'
main_config_path.write_text(json.dumps(main_config, indent=1) + '\n')

remote_args = with_spec(base_args)
_remote_cache = os.environ.get('SPEC285_REMOTE_CACHE')
if _remote_cache:
    for _i, _value in enumerate(remote_args):
        if _value == '--expert-cache' and _i + 1 < len(remote_args):
            remote_args[_i + 1] = _remote_cache
for index, value in enumerate(remote_args):
    if value == '--gpu' and index + 1 < len(remote_args):
        remote_args[index + 1] = '1'
_remote_vram = os.environ.get('SPEC285_REMOTE_VRAM')
if _remote_vram:
    for _i, _value in enumerate(remote_args):
        if _value == '--vram-reserve-mib' and _i + 1 < len(remote_args):
            remote_args[_i + 1] = _remote_vram
_remote_ctx = os.environ.get('SPEC285_REMOTE_CTX')
if _remote_ctx:
    for _i, _value in enumerate(remote_args):
        if _value == '--max-context' and _i + 1 < len(remote_args):
            remote_args[_i + 1] = _remote_ctx
remote_args += ['--ple-io', 'direct', '--expert-partition', '1/2',
                '--expert-cache-device1', REMOTE_SLOTS]
if os.environ.get('SPEC285_NO_TOKEN_GRAPH'):
    remote_args.append('--no-token-graph')
remote_env = dict(base_env,
                  STRATA_NDNSF_EP_ROLE='remote',
                  STRATA_NDNSF_EP_BLOCK='1',
                  STRATA_NDNSF_EP_PARTITION='1/2',
                  STRATA_NDNSF_EP_LAYER=LAYER)
if _NO_ADMISSION:
    remote_env['STRATA_NDNSF_EP_NO_ADMISSION'] = '1'

main_app, main_probe = socket.socketpair()
main_out_app, main_probe_out = socket.socketpair()
peer_in_app, peer_probe_out = socket.socketpair()
peer_out_app, peer_probe_in = socket.socketpair()
for oracle_key in ('NDNSF_MOE_ORACLE_DIR', 'NDNSF_MOE_ORACLE_LAYER'):
    if oracle_key in os.environ:
        remote_env[oracle_key] = os.environ[oracle_key]
if 'STRATA_SINGLE_GROUP' in os.environ: remote_env['STRATA_SINGLE_GROUP'] = os.environ['STRATA_SINGLE_GROUP']
if 'STRATA_NDNSF_EP_TRUE_EP' in os.environ: remote_env['STRATA_NDNSF_EP_TRUE_EP'] = os.environ['STRATA_NDNSF_EP_TRUE_EP']
if 'STRATA_NDNSF_EP_NO_ADMISSION' in os.environ: remote_env['STRATA_NDNSF_EP_NO_ADMISSION'] = os.environ['STRATA_NDNSF_EP_NO_ADMISSION']
if 'STRATA_QFUSE' in os.environ: remote_env['STRATA_QFUSE'] = os.environ['STRATA_QFUSE']
if 'NDNSF_MOE_REDO_Q8' in os.environ: remote_env['NDNSF_MOE_REDO_Q8'] = os.environ['NDNSF_MOE_REDO_Q8']
if 'NDNSF_MOE_DUMP_HELPER_Q8' in os.environ: remote_env['NDNSF_MOE_DUMP_HELPER_Q8'] = os.environ['NDNSF_MOE_DUMP_HELPER_Q8']
if 'NDNSF_MOE_DIAG' in os.environ: remote_env['NDNSF_MOE_DIAG'] = os.environ['NDNSF_MOE_DIAG']
if 'NDNSF_MOE_DUMP_LAYER' in os.environ: remote_env['NDNSF_MOE_DUMP_LAYER'] = os.environ['NDNSF_MOE_DUMP_LAYER']
if 'NDNSF_MOE_DUMP_PARTS' in os.environ: remote_env['NDNSF_MOE_DUMP_PARTS'] = os.environ['NDNSF_MOE_DUMP_PARTS']
if 'STRATA_DIAG_ALLOW_SERVE' in os.environ:
    remote_env['STRATA_DIAG_ALLOW_SERVE'] = os.environ['STRATA_DIAG_ALLOW_SERVE']
if 'NDNSF_MOE_FULL_SYNC' in os.environ: remote_env['NDNSF_MOE_FULL_SYNC'] = os.environ['NDNSF_MOE_FULL_SYNC']
if os.environ.get('STRATA_NDNSF_EP_ALL_LAYERS'):
    remote_env.pop('STRATA_NDNSF_EP_LAYER', None)
remote_env['STRATA_NDNSF_EP_MAIN_FD'] = str(peer_in_app.fileno())
remote_env['STRATA_NDNSF_EP_REMOTE_FD'] = str(peer_out_app.fileno())

remote_log_path = OUTPUT / 'remote-engine.log'
remote_log = remote_log_path.open('w')
remote_process = None
probe_process = None
benchmark_process = None
try:
    remote_process = subprocess.Popen(
        remote_args, env=remote_env, stdin=subprocess.PIPE,
        stdout=remote_log, stderr=subprocess.STDOUT,
        pass_fds=(peer_in_app.fileno(), peer_out_app.fileno()))
    peer_in_app.close()
    peer_out_app.close()

    deadline = time.time() + 240
    while time.time() < deadline:
        if remote_process.poll() is not None:
            raise RuntimeError('remote role exited before READY')
        if 'READY ' in remote_log_path.read_text(errors='replace'):
            break
        time.sleep(0.5)
    else:
        raise RuntimeError('remote role did not become READY')

    print('debug fds probe main/main_out/peer_out/peer_in =',
          main_probe.fileno(), main_probe_out.fileno(),
          peer_probe_out.fileno(), peer_probe_in.fileno(),
          'remote pid', remote_process.pid, flush=True)
    for fd in (7, 9):
        try:
            print('debug remote fd', fd, os.readlink(f'/proc/{remote_process.pid}/fd/{fd}'), flush=True)
        except OSError as exc:
            print('debug remote fd', fd, 'ERR', exc, flush=True)
    print('debug parent peer fds', peer_probe_out.fileno(),
          os.readlink(f'/proc/self/fd/{peer_probe_out.fileno()}'),
          peer_probe_in.fileno(),
          os.readlink(f'/proc/self/fd/{peer_probe_in.fileno()}'), flush=True)
    time.sleep(2)
    print('debug remote fds after 2s', sorted(os.listdir(f'/proc/{remote_process.pid}/fd')), flush=True)
    probe_env = dict(os.environ,
                     LD_LIBRARY_PATH='/home/featurize/NDN/NDNSF/build',
                     NDNSF_MOE_PROBE_DIRECT_UNIX='1',
                     NDNSF_MOE_PROBE_EP_BLOCK='1',
                     NDNSF_MOE_PROBE_EP_MAIN_FD=str(main_probe.fileno()),
                     NDNSF_MOE_PROBE_EP_REMOTE_FD=str(main_probe_out.fileno()),
                     NDNSF_MOE_PROBE_EP_PEER_MAIN_FD=str(peer_probe_out.fileno()),
                     NDNSF_MOE_PROBE_EP_PEER_REMOTE_FD=str(peer_probe_in.fileno()),
                     NDNSF_MOE_PROBE_ROUNDS='1',
                     NDNSF_MOE_PROBE_ROWS='1',
                     NDNSF_MOE_PROBE_MANIFEST=MANIFEST)
    # Default to the member-only data plane for the Spec 285 two-role harness:
    # the member MAC + AEAD authenticate each segment directly, so the
    # manifest root is redundant and the per-block exchange is cheaper.
    probe_env.setdefault('NDNSF_MOE_PROBE_MEMBER_MAC', 'memberonly')
    if _NO_ADMISSION:
        probe_env['NDNSF_MOE_PROBE_EP_NO_ADMISSION'] = '1'
    probe_log = (OUTPUT / 'probe.log').open('w')
    probe_process = subprocess.Popen(
        [str(PROBE), '--log_level=message',
         '--run_test=Spec282SparseExpertTransport/'
         'SparseMoeDispatchAndReturnReuseProtectedExactTransport'],
        env=probe_env, stdout=probe_log, stderr=probe_log,
        pass_fds=(main_probe.fileno(), main_probe_out.fileno(),
                  peer_probe_out.fileno(), peer_probe_in.fileno()))
    main_probe.close()
    main_probe_out.close()
    peer_probe_out.close()
    peer_probe_in.close()

    bench_log = (OUTPUT / 'benchmark-driver.log').open('w')
    benchmark_process = subprocess.Popen(
        ['/usr/bin/python3', str(BENCH), str(main_config_path),
         str(OUTPUT / 'benchmark'), '--rounds', ROUNDS, '--layer', LAYER,
         '--remote-slots', REMOTE_SLOTS,
         '--relay-fds', str(main_app.fileno()), str(main_out_app.fileno())],
        pass_fds=(main_app.fileno(), main_out_app.fileno()),
        stdout=bench_log, stderr=bench_log)
    main_app.close()
    main_out_app.close()

    bench_exit = benchmark_process.wait(timeout=745)
    try:
        probe_exit = probe_process.wait(timeout=30)
    except subprocess.TimeoutExpired:
        probe_process.terminate()
        probe_exit = probe_process.wait(timeout=10)
    print('debug after probe wait remote poll', remote_process.poll(),
          'remote fd7', os.readlink(f'/proc/{remote_process.pid}/fd/7') if os.path.exists(f'/proc/{remote_process.pid}/fd/7') else 'missing',
          'remote fds', sorted(os.listdir(f'/proc/{remote_process.pid}/fd')) if os.path.exists(f'/proc/{remote_process.pid}/fd') else 'gone', flush=True)
finally:
    for sock in (main_app, main_probe, main_out_app, main_probe_out,
                 peer_in_app, peer_probe_out, peer_out_app, peer_probe_in):
        try:
            sock.close()
        except OSError:
            pass
    for proc in (benchmark_process, probe_process):
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
    if remote_process is not None:
        if remote_process.poll() is None:
            try:
                remote_process.stdin.close()
            except OSError:
                pass
            remote_process.terminate()
            try:
                remote_process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                remote_process.kill()
        remote_exit = remote_process.poll()
    else:
        remote_exit = None
    if remote_log is not None:
        remote_log.close()

summary = dict(benchmarkExit=bench_exit, probeExit=probe_exit,
               remoteExit=remote_exit, rounds=ROUNDS, layer=LAYER,
               remoteSlots=REMOTE_SLOTS, manifest=MANIFEST)
bench_summary = OUTPUT / 'benchmark' / 'summary.jsonl'
if bench_summary.is_file() and bench_summary.read_text().strip():
    row = json.loads(bench_summary.read_text().splitlines()[0])
    summary.update(decodeTokS=row.get('decode_tok_s'),
                   tokenMatch=row.get('token_match'),
                   ttftS=row.get('ttft_s'))
probe_text = (OUTPUT / 'probe.log').read_text(errors='replace') if (OUTPUT / 'probe.log').is_file() else ''
summary['dispatchCount'] = probe_text.count('NDNSF_MOE_PROBE_DISPATCH_WALL_MS')
summary['returnCount'] = probe_text.count('NDNSF_MOE_PROBE_RETURN_WALL_MS')
(OUTPUT / 'two-role-summary.json').write_text(json.dumps(summary, indent=1) + '\n')
print(json.dumps(summary, indent=1))
