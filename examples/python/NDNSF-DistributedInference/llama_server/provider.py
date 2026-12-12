#!/usr/bin/env python3
"""Start an independent native Provider for LlamaServer."""

from native_actor import run_actor


def main(argv=None):
    return run_actor("di-native-provider", __doc__, argv)


if __name__ == "__main__":
    raise SystemExit(main())
