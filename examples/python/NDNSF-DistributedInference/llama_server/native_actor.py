"""Launch an installed native LlamaServer example actor in this process."""

import argparse
import os
from pathlib import Path


def add_launch_options(parser):
    parser.add_argument("--prefix", type=Path, default=Path("/usr/local"),
                        help="installed NDNSF stack prefix")
    parser.add_argument("--dry-run", action="store_true",
                        help="report the chosen executable without launching it")


def execute_actor(executable, parser, args, arguments):
    prefix = args.prefix.resolve()
    binary = prefix / "bin" / executable
    if not binary.is_file() or not os.access(binary, os.X_OK):
        parser.error(f"installed native executable is unavailable: {binary}")
    if args.dry_run:
        print(f"LLAMA_SERVER_NATIVE_ACTOR executable={binary} arguments={len(arguments)}")
        return 0
    if not arguments:
        parser.error("the actor's native arguments are required")
    environment = os.environ.copy()
    library_path = [str(prefix / "lib")]
    if environment.get("LD_LIBRARY_PATH"):
        library_path.append(environment["LD_LIBRARY_PATH"])
    environment["LD_LIBRARY_PATH"] = os.pathsep.join(library_path)
    os.execve(str(binary), [str(binary), *arguments], environment)


def run_actor(executable, description, argv=None):
    parser = argparse.ArgumentParser(description=description, allow_abbrev=False,
                                     epilog="Pass the actor's native flags after --.")
    add_launch_options(parser)
    parser.add_argument("arguments", nargs=argparse.REMAINDER, help="native executable arguments")
    args = parser.parse_args(argv)
    arguments = args.arguments[1:] if args.arguments[:1] == ["--"] else args.arguments
    return execute_actor(executable, parser, args, arguments)
