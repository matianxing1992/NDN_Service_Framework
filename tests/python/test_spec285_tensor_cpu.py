"""Host-only checks for the expert-stream tensor CPU options."""

from contextlib import ExitStack, contextmanager
import os
from pathlib import Path
import runpy
import select
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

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
def _actor():
    with subprocess.Popen([sys.executable, '-c', _CHILD], stdin=subprocess.PIPE,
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
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            output = root / 'output'
            result = subprocess.run(
                [sys.executable, str(SCRIPT), str(root / 'missing.json'), str(output),
                 '--tensor-batch-workers'],
                cwd=ROOT, capture_output=True, text=True, timeout=TIMEOUT)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertIn('needs --tensor-cpu', result.stderr)
            self.assertFalse(output.exists())

    @unittest.skipUnless(
        sys.platform.startswith('linux') and all(hasattr(os, name) for name in (
            'sched_getaffinity', 'sched_setaffinity', 'sched_getscheduler',
            'sched_setscheduler', 'SCHED_BATCH', 'SCHED_OTHER')),
        'requires Linux scheduler and affinity APIs')
    def test_worker_policy_and_drift(self):
        if not Path('/proc/self/task').is_dir() or os.sched_getscheduler(0) != os.SCHED_OTHER:
            self.skipTest('requires procfs and normal scheduling')
        with patch.object(sys, 'path', [str(SCRIPT.parent), *sys.path]):
            check = runpy.run_path(str(SCRIPT))['check_tensor_cpu']
        parent = os.sched_getaffinity(0)
        cpu = min(parent)
        counts = {role: 2 for role in ROLES}
        with ExitStack() as stack:
            actors = {role: stack.enter_context(_actor()) for role in ROLES}
            for batch in (False, True):
                self.assertEqual(check(actors, cpu, bind=True, batch_workers=batch), counts)
                self.assertEqual(check(actors, cpu, batch_workers=batch), counts)
                for role, proc in actors.items():
                    for task in Path(f'/proc/{proc.pid}/task').iterdir():
                        tid = int(task.name)
                        worker = role != 'fast' and tid != proc.pid
                        expected = os.SCHED_BATCH if batch and worker else os.SCHED_OTHER
                        self.assertEqual(os.sched_getaffinity(tid), {cpu})
                        self.assertEqual(os.sched_getscheduler(tid), expected)
            pid = actors['main'].pid
            worker, = [int(p.name) for p in Path(f'/proc/{pid}/task').iterdir()
                       if int(p.name) != pid]
            os.sched_setscheduler(worker, os.SCHED_OTHER, os.sched_param(0))
            with self.assertRaisesRegex(RuntimeError, 'unexpected scheduling policy'):
                check(actors, cpu, batch_workers=True)
            self.assertEqual(os.sched_getaffinity(0), parent)
            self.assertEqual(os.sched_getscheduler(0), os.SCHED_OTHER)
        self.assertTrue(all(proc.returncode == 0 for proc in actors.values()))
        with self.assertRaisesRegex(RuntimeError, 'main exited'):
            check(actors, cpu, batch_workers=True)


if __name__ == '__main__':
    unittest.main()
