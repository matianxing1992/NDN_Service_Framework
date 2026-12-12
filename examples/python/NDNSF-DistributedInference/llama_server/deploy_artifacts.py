#!/usr/bin/env python3
"""Publish a GGUF chat model into a running DistributedRepo deployment."""

import argparse
import json
from pathlib import Path

from native_actor import add_launch_options, execute_actor


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    add_launch_options(parser)
    parser.add_argument("--config", required=True, type=Path,
                        help="native GGUF requester JSON with model_input.mode=publish-stored")
    args = parser.parse_args(argv)
    try:
        config = json.loads(args.config.read_bytes())
        schema = config["schema"]
        mode = config["model_input"]["mode"]
        adapter = config["catalog"]["model"]["adapter"]["name"]
        splitter = config["catalog"]["splitter"]["kind"]
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.error(f"cannot read native GGUF publication config: {error}")
    if (schema != "ndnsf-di-native-requester-v1" or mode != "publish-stored" or
            adapter != "gguf-llama-chat" or splitter != "GGUF_FOLDER"):
        parser.error("--config must select GGUF chat and model_input.mode=publish-stored")
    return execute_actor("DI_NativeRequester", parser, args,
                         ["--config", str(args.config.resolve()), "--prepare-only"])


if __name__ == "__main__":
    raise SystemExit(main())
