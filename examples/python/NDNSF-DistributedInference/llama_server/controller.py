#!/usr/bin/env python3
"""Start the native Controller for a LlamaServer deployment."""

from native_actor import run_actor


def main(argv=None):
    return run_actor("App_ServiceController", __doc__, argv)


if __name__ == "__main__":
    raise SystemExit(main())
