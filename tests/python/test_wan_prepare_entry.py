"""Guard the Wan preparation entry against argument-order regressions.

The owner scripts call ``prepare`` positionally from ``main``.  A new keyword
parameter must be appended after the existing positional ones, otherwise every
real cold preparation raises ``TypeError: got multiple values`` before touching
any input.  This test binds the call exactly like ``main`` and checks only that
the binding succeeds; the body is expected to fail on missing fixture paths.
"""

import importlib.util
from pathlib import Path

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
    except TypeError as error:
        message = str(error)
        assert "multiple values" not in message, message
        assert "positional argument follows" not in message, message
    except (OSError, ValueError, KeyError, RuntimeError):
        pass
