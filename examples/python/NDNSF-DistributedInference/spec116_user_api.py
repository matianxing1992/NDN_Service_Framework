#!/usr/bin/env python3
"""Submit one complete text request through the installed NDNSF-DI SDK."""

from __future__ import annotations

import argparse
from pathlib import Path
import sys

from ndnsf_distributed_inference import api


def run(config: Path, value: api.Input, options: api.RequestOptions,
        *, model_key: str = "default", preparation_timeout_s: float = 60) -> api.Result:
    runtime_config = api.RuntimeConfig()
    runtime_config.native_config_path = str(config.resolve(strict=True))
    with api.Runtime.open(runtime_config) as runtime:
        user = runtime.user()
        model = user.prepare(model_key, timeout_s=preparation_timeout_s)
        request = user.request(model, value, options=options)
        try:
            return request.result()
        except BaseException:
            request.cancel()
            raise


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True, type=Path)
    parser.add_argument("--model-key", default="default")
    parser.add_argument("--prompt", default="Explain NDN in one sentence.")
    parser.add_argument("--max-new-tokens", type=int, default=32)
    parser.add_argument("--timeout-s", type=float, default=60)
    args = parser.parse_args()

    options = api.RequestOptions()
    options.timeout_s = args.timeout_s
    options.output_mode = "TOKEN_STREAMING"
    options.stream = api.StreamOptions()
    generation = api.GenerationOptions()
    generation.max_new_tokens = args.max_new_tokens
    options.generation = generation
    result = run(args.config, api.Input.text(args.prompt), options, model_key=args.model_key)
    sys.stdout.buffer.write(bytes(result.payload))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
