#!/usr/bin/env python3
"""Verify the installed LlamaServer stack and persistent GGUF cache restore on MiniNDN."""

from pathlib import Path
import runpy


def main(argv=None):
    root = Path(__file__).resolve().parents[1]
    fixture = runpy.run_path(str(root / "tests/minindn/run-spec236-llama-chat.py"))
    status = fixture["main"](argv, include_repo_cache=True)
    if status == 0:
        print("NDNSF_DI_LLAMA_SERVER_SMOKE_OK")
    return status


if __name__ == "__main__":
    raise SystemExit(main())
