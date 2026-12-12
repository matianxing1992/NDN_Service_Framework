#!/usr/bin/env python3
"""Run the native llama-server semantic-cache experiment on a private MiniNDN topology."""

from pathlib import Path
import runpy


def main():
    root = Path(__file__).resolve().parents[4]
    experiment = runpy.run_path(str(root / "tests/minindn/run-spec236-llama-chat.py"))
    return experiment["main"](network_smoke=True)


if __name__ == "__main__":
    raise SystemExit(main())
