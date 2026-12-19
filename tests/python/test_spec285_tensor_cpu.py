"""Host-only checks for the expert-stream tensor CPU options."""

from contextlib import ExitStack, contextmanager
import os
from pathlib import Path
import runpy
import select
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'Experiments/qwen4-ep/run-expert-stream.py'
ROLES = ('main', 'remote', 'fast')
TIMEOUT = 10

_CHILD = """
import sys
import threading
done = threading.Event()
threading.Thread(target=done.wait, args=(30,)).start()
print('ready', flush=True)
sys.stdin.readline()
done.set()
"""


@contextmanager
def _actor(*, host=False):
    label = "with open('/proc/self/comm', 'w') as f: f.write('strata-host')\n" if host else ""
    with subprocess.Popen([sys.executable, '-c', label + _CHILD], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE) as proc:
        try:
            ready, _, _ = select.select([proc.stdout], [], [], TIMEOUT)
            if not ready or proc.stdout.readline() != b'ready\n':
                raise AssertionError('actor did not become ready')
            yield proc
        finally:
            proc.stdin.close()
            try:
                proc.wait(timeout=TIMEOUT)
            except subprocess.TimeoutExpired:
                proc.kill()
                raise


class TensorCpuTest(unittest.TestCase):
    def test_cli_batch_workers_requires_tensor_cpu(self):
        self._cli_error('--tensor-batch-workers', message='needs --tensor-cpu')

    def _cli_error(self, *args, message):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            output = root / 'output'
            result = subprocess.run(
                [sys.executable, str(SCRIPT), str(root / 'missing.json'), str(output), *args],
                cwd=ROOT, capture_output=True, text=True, timeout=TIMEOUT)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn(message, result.stderr)
            self.assertFalse(output.exists())

    @unittest.skipUnless(hasattr(os, 'sched_getaffinity'),
                         'requires Linux CPU affinity APIs')
    def test_cli_tensor_cpus_validation(self):
        self._cli_error('--tensor-cpus', '0', '1', '2',
                        message='--tensor-cpus needs --fast-forwarder')
        self._cli_error('--tensor-cpu', '0', '--tensor-cpus', '0', '1', '2',
                        message='not allowed with argument')
        cpu = str(max(os.sched_getaffinity(0)) + 1)
        self._cli_error('--fast-forwarder', '--tensor-cpu', cpu,
                        message='--tensor-cpu outside allowed CPUs')
        self._cli_error('--fast-forwarder', '--tensor-cpus', '0', '1', cpu,
                        message='--tensor-cpus outside allowed CPUs')

    @unittest.skipUnless(hasattr(os, 'sched_getaffinity'),
                         'requires Linux CPU affinity APIs')
    def test_cli_tensor_poll_cpus_validation(self):
        allowed = sorted(os.sched_getaffinity(0))
        outside = max(allowed) + 1
        if len(allowed) >= 4:
            distinct = [str(cpu) for cpu in allowed[:4]] + [str(outside)]
        else:
            distinct = [str(outside + offset) for offset in range(5)]
        duplicate = [distinct[0], distinct[0], *distinct[2:]]
        single_trunk = ('--edge-mac', '--exact-decode-returns',
                        '--exact-decode-dispatches', '--direction-mac',
                        '--fast-forwarder')
        self._cli_error('--tensor-poll-cpus', *duplicate,
                        message='--tensor-poll-cpus needs --fast-forwarder')
        self._cli_error('--fast-forwarder', '--tensor-batch-workers',
                        '--tensor-poll-cpus', *duplicate,
                        message='needs --dual-trunk or --direction-mac')
        self._cli_error('--fast-forwarder', '--edge-mac',
                        '--exact-decode-returns', '--exact-decode-dispatches',
                        '--tensor-poll-cpus', *distinct,
                        message='needs --dual-trunk or --direction-mac')
        self._cli_error(*single_trunk, '--tensor-batch-workers',
                        '--tensor-poll-cpus', *distinct,
                        message='incompatible with --tensor-batch-workers')
        self._cli_error(*single_trunk, '--tensor-poll-cpus', *duplicate,
                        message='five distinct CPUs')
        self._cli_error(*single_trunk, '--tensor-poll-cpus', *distinct,
                        message='outside allowed CPUs')
        self._cli_error('--fast-forwarder', '--dual-trunk',
                        '--tensor-batch-workers', '--tensor-poll-cpus', *duplicate,
                        message='incompatible with --tensor-batch-workers')
        self._cli_error('--fast-forwarder', '--dual-trunk',
                        '--tensor-poll-cpus', *duplicate,
                        message='five distinct CPUs')
        self._cli_error('--fast-forwarder', '--dual-trunk',
                        '--tensor-poll-cpus', *distinct,
                        message='outside allowed CPUs')
        self._cli_error('--tensor-cpu', '0', '--tensor-poll-cpus', *distinct,
                        message='not allowed with argument')

    @unittest.skipUnless(hasattr(os, 'sched_getaffinity'),
                         'requires Linux CPU affinity APIs')
    def test_cli_strata_host_cpus_requires_tensor_poll_cpus(self):
        allowed = [str(cpu) for cpu in sorted(os.sched_getaffinity(0))]
        host = allowed[:2] if len(allowed) >= 2 else allowed * 2
        self._cli_error('--strata-host-cpus', *host,
                        message='--strata-host-cpus needs --tensor-poll-cpus')

    @unittest.skipUnless(sys.platform == 'linux' and os.uname().machine == 'x86_64',
                         'requires Linux x86-64 task syscalls')
    def test_share_only_owned_relay_reader(self):
        with patch.object(sys, 'path', [str(SCRIPT.parent), *sys.path]):
            check = runpy.run_path(str(SCRIPT))['check_remote_worker']
        actor = Mock(pid=os.getpid())
        actor.poll.return_value = None
        cpus = sorted(os.sched_getaffinity(0))
        child = """
import os, socket, sys, threading
sock = socket.socket(fileno=int(os.environ['STRATA_NDNSF_EP_MAIN_FD']))
for line in sys.stdin:
    threading.Thread(target=sock.recv, args=(16,)).start()
"""
        with ExitStack() as stack:
            rx, tx = (stack.enter_context(sock) for sock in socket.socketpair())
            env = dict(os.environ, STRATA_NDNSF_EP_ROLE='remote',
                       STRATA_NDNSF_EP_MAIN_FD=str(rx.fileno()))
            proc = stack.enter_context(subprocess.Popen(
                [sys.executable, '-c', child], stdin=subprocess.PIPE, env=env,
                pass_fds=(rx.fileno(),)))
            stack.callback(proc.kill)
            stack.enter_context(patch.object(os, 'getpgid', return_value=actor.pid))
            receipt = dict(gpuProcesses=dict(remote=dict(pid=proc.pid)),
                           tensorCpu=dict(cpu=dict(remoteWorkers=cpus[0])))

            def probe(**options):
                check(dict(remote=actor), receipt, sys.executable, **options)

            with self.assertRaisesRegex(RuntimeError, 'not found'):
                probe()
            probe(bind=True)
            self.assertNotIn('strataWorkerCpu', receipt)
            proc.stdin.write(b'1\n')
            proc.stdin.flush()
            deadline = time.monotonic() + TIMEOUT
            while 'strataWorkerCpu' not in receipt and time.monotonic() < deadline:
                time.sleep(0.01)
                probe(bind=True)
            worker = receipt['strataWorkerCpu']
            self.assertNotEqual(worker['tid'], proc.pid)
            self.assertEqual(os.sched_getaffinity(proc.pid), set(cpus))
            self.assertEqual(os.sched_getaffinity(worker['tid']), {cpus[0]})
            probe()
            self.assertEqual(worker['checkedRounds'], 1)
            with patch.dict(worker, startTicks=-1), self.assertRaisesRegex(RuntimeError, 'identity'):
                probe()
            if len(cpus) > 1:
                os.sched_setaffinity(worker['tid'], {cpus[1]})
                with self.assertRaisesRegex(RuntimeError, 'affinity changed'):
                    probe()
            del receipt['strataWorkerCpu']
            proc.stdin.write(b'2\n')
            proc.stdin.flush()
            deadline = time.monotonic() + TIMEOUT
            with self.assertRaisesRegex(RuntimeError, 'ambiguous'):
                while time.monotonic() < deadline:
                    time.sleep(0.01)
                    probe(bind=True)
            tx.shutdown(socket.SHUT_WR)
            proc.stdin.close()
            self.assertEqual(proc.wait(timeout=TIMEOUT), 0)

    def test_cli_share_remote_worker_cpu_requires_strata_host_cpus(self):
        self._cli_error('--share-remote-worker-cpu',
                        message='--share-remote-worker-cpu needs --strata-host-cpus')

    def test_cli_share_remote_worker_cpu_rejects_dual_trunk(self):
        self._cli_error('--share-remote-worker-cpu', '--dual-trunk',
                        message='--share-remote-worker-cpu is unavailable with --dual-trunk')

    @unittest.skipUnless(hasattr(os, 'sched_getaffinity'),
                         'requires Linux CPU affinity APIs')
    def test_cli_strata_host_cpus_validation(self):
        allowed = sorted(os.sched_getaffinity(0))
        if len(allowed) < 6:
            self.skipTest('requires six allowed CPUs')
        cpus = [str(cpu) for cpu in allowed]
        tensor = cpus[:5]
        self._cli_error('--dual-trunk', '--fast-forwarder',
                        '--tensor-poll-cpus', *tensor,
                        '--strata-host-cpus', cpus[5], cpus[5],
                        message='needs seven distinct CPUs')
        self._cli_error('--dual-trunk', '--fast-forwarder',
                        '--tensor-poll-cpus', *tensor,
                        '--strata-host-cpus', cpus[0], cpus[5],
                        message='needs seven distinct CPUs')
        self._cli_error('--dual-trunk', '--fast-forwarder',
                        '--tensor-poll-cpus', *tensor,
                        '--strata-host-cpus', cpus[5], str(max(allowed) + 1),
                        message='--strata-host-cpus outside allowed CPUs')

    @unittest.skipUnless(sys.platform.startswith('linux') and hasattr(os, 'sched_getaffinity'),
                         'requires Linux CPU affinity APIs')
    def test_strata_host_readiness_ownership_and_drift(self):
        allowed = os.sched_getaffinity(0)
        if len(allowed) < 2 or not Path('/proc/self/task').is_dir():
            self.skipTest('requires two CPUs and procfs')
        cpus = dict(zip(('main', 'remote'), sorted(allowed)))
        with patch.object(sys, 'path', [str(SCRIPT.parent), *sys.path]):
            check = runpy.run_path(str(SCRIPT))['check_strata_hosts']
        actor = Mock(pid=os.getpid())
        actor.poll.return_value = None
        actors = dict(main=actor, remote=actor)
        with _actor(host=True) as main, _actor(host=True) as remote, _actor() as starting:
            backends = dict(main=dict(pid=main.pid), remote=dict(pid=starting.pid))
            with patch.object(os, 'getpgid', return_value=actor.pid) as group:
                self.assertFalse(check(actors, backends, cpus, bind=True))
                self.assertEqual(os.sched_getaffinity(main.pid), allowed)
                backends['remote']['pid'] = remote.pid
                group.return_value = remote.pid
                with self.assertRaisesRegex(RuntimeError, 'no longer owns'):
                    check(actors, backends, cpus, bind=True)
                group.return_value = actor.pid
                self.assertTrue(check(actors, backends, cpus, bind=True))
                self.assertTrue(check(actors, backends, cpus))
                for role, backend in backends.items():
                    pid = backend['pid']
                    self.assertEqual(os.sched_getaffinity(pid), {cpus[role]})
                    worker, = [int(t.name) for t in Path(f'/proc/{pid}/task').iterdir()
                               if int(t.name) != pid]
                    self.assertEqual(os.sched_getaffinity(worker), allowed)
                os.sched_setaffinity(remote.pid, {cpus['main']})
                with self.assertRaisesRegex(RuntimeError, 'remote Strata host CPU affinity changed'):
                    check(actors, backends, cpus)

    @unittest.skipUnless(
        sys.platform.startswith('linux') and
        all(hasattr(os, name) for name in ('sched_getaffinity', 'sched_setaffinity')),
        'requires Linux CPU affinity APIs')
    def test_five_cpu_tensor_poll_binding_and_drift(self):
        parent = os.sched_getaffinity(0)
        if len(parent) < 5:
            self.skipTest('requires five allowed CPUs')
        if not Path('/proc/self/task').is_dir():
            self.skipTest('requires procfs')
        keys = ('main', 'mainWorkers', 'remote', 'remoteWorkers', 'fast')
        cpus = dict(zip(keys, sorted(parent)))
        with patch.object(sys, 'path', [str(SCRIPT.parent), *sys.path]):
            check = runpy.run_path(str(SCRIPT))['check_tensor_cpu']
        counts = {role: 2 for role in ROLES}
        with ExitStack() as stack:
            actors = {role: stack.enter_context(_actor()) for role in ROLES}
            self.assertEqual(check(actors, cpus, bind=True), counts)
            self.assertEqual(check(actors, cpus, bind=False), counts)
            for role, proc in actors.items():
                for task in Path(f'/proc/{proc.pid}/task').iterdir():
                    tid = int(task.name)
                    if role == 'fast':
                        expected = cpus['fast']
                    elif tid == proc.pid:
                        expected = cpus[role]
                    else:
                        expected = cpus[role + 'Workers']
                    self.assertEqual(os.sched_getaffinity(tid), {expected})
            remote = actors['remote']
            worker, = [int(p.name) for p in Path(f'/proc/{remote.pid}/task').iterdir()
                       if int(p.name) != remote.pid]
            os.sched_setaffinity(worker, {cpus['remote']})
            with self.assertRaisesRegex(RuntimeError, 'remote threads not confined'):
                check(actors, cpus, bind=False)
            os.sched_setaffinity(worker, {cpus['remoteWorkers']})
            self.assertEqual(check(actors, cpus, bind=False), counts)
            self.assertEqual(os.sched_getaffinity(0), parent)
        self.assertTrue(all(proc.returncode == 0 for proc in actors.values()))

    @unittest.skipUnless(
        sys.platform.startswith('linux') and all(hasattr(os, name) for name in (
            'sched_getaffinity', 'sched_setaffinity', 'sched_getscheduler',
            'sched_setscheduler', 'SCHED_BATCH', 'SCHED_OTHER')),
        'requires Linux scheduler and affinity APIs')
    def test_worker_policy_and_drift(self):
        self._check_workers(min(os.sched_getaffinity(0)))

    @unittest.skipUnless(
        sys.platform.startswith('linux') and all(hasattr(os, name) for name in (
            'sched_getaffinity', 'sched_setaffinity', 'sched_getscheduler',
            'sched_setscheduler', 'SCHED_BATCH', 'SCHED_OTHER')),
        'requires Linux scheduler and affinity APIs')
    def test_per_role_cpu_and_drift(self):
        parent = os.sched_getaffinity(0)
        if len(parent) < len(ROLES):
            self.skipTest('requires one CPU per role')
        self._check_workers(dict(zip(ROLES, sorted(parent))))

    def _check_workers(self, cpus):
        parent = os.sched_getaffinity(0)
        if not Path('/proc/self/task').is_dir() or os.sched_getscheduler(0) != os.SCHED_OTHER:
            self.skipTest('requires procfs and normal scheduling')
        with patch.object(sys, 'path', [str(SCRIPT.parent), *sys.path]):
            check = runpy.run_path(str(SCRIPT))['check_tensor_cpu']
        counts = {role: 2 for role in ROLES}
        with ExitStack() as stack:
            actors = {role: stack.enter_context(_actor()) for role in ROLES}
            for batch in (False, True):
                self.assertEqual(check(actors, cpus, bind=True, batch_workers=batch), counts)
                self.assertEqual(check(actors, cpus, batch_workers=batch), counts)
                for role, proc in actors.items():
                    for task in Path(f'/proc/{proc.pid}/task').iterdir():
                        tid = int(task.name)
                        worker = role != 'fast' and tid != proc.pid
                        expected = os.SCHED_BATCH if batch and worker else os.SCHED_OTHER
                        self.assertEqual(os.sched_getaffinity(tid), {cpus[role] if isinstance(cpus, dict) else cpus})
                        self.assertEqual(os.sched_getscheduler(tid), expected)
            pid = actors['main'].pid
            worker, = [int(p.name) for p in Path(f'/proc/{pid}/task').iterdir()
                       if int(p.name) != pid]
            if isinstance(cpus, dict):
                os.sched_setaffinity(worker, {cpus['remote']})
                with self.assertRaisesRegex(RuntimeError, 'main threads not confined'):
                    check(actors, cpus, batch_workers=True)
                os.sched_setaffinity(worker, {cpus['main']})
                self.assertEqual(check(actors, cpus, batch_workers=True), counts)
            os.sched_setscheduler(worker, os.SCHED_OTHER, os.sched_param(0))
            with self.assertRaisesRegex(RuntimeError, 'unexpected scheduling policy'):
                check(actors, cpus, batch_workers=True)
            self.assertEqual(os.sched_getaffinity(0), parent)
            self.assertEqual(os.sched_getscheduler(0), os.SCHED_OTHER)
        self.assertTrue(all(proc.returncode == 0 for proc in actors.values()))
        with self.assertRaisesRegex(RuntimeError, 'main exited'):
            check(actors, cpus, batch_workers=True)


if __name__ == '__main__':
    unittest.main()
