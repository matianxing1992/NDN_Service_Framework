#!/usr/bin/env python3
"""Prepare the offline UCI handwritten-digit cache for Spec 294.

Only the two preprocessed tables `optdigits.tra` and `optdigits.tes` are
needed.  This helper never downloads: it accepts an existing cache directory
and, optionally, the original UCI archive to extract those two members from.
It verifies the archive digest (when given), each raw table's SHA-256 against
the values pinned by `specs/294-di-distributed-training/plan.md`, the exact
row counts and the 65-integer row format, then prints a compact receipt.
"""

from __future__ import annotations

import argparse
import hashlib
import sys
import zipfile
from pathlib import Path

TABLES = {
    "optdigits.tra": {
        "sha256": "e1b683cc211604fe8fd8c4417e6a69f31380e0c61d4af22e93cc21e9257ffedd",
        "rows": 3823,
    },
    "optdigits.tes": {
        "sha256": "6ebb3d2fee246a4e99363262ddf8a00a3c41bee6014c373ed9d9216ba7f651b8",
        "rows": 1797,
    },
}
ARCHIVE_NAME = "optical+recognition+of+handwritten+digits.zip"
ARCHIVE_SHA256 = "0d7b054fea010270e9b3f06411c654c5e59547732ad626381980baffe0a23fb0"


def digest(path: Path) -> str:
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            value.update(block)
    return value.hexdigest()


def verify_table(path: Path, name: str) -> None:
    expected = TABLES[name]
    if not path.is_file():
        raise SystemExit(f"missing raw table: {path}")
    # Plan.md checks the SHA-256 of the original file bytes.  The existing
    # cache also holds a copy under `download/`; both must agree when present.
    actual = digest(path)
    if actual != expected["sha256"]:
        raise SystemExit(f"{path}: SHA-256 {actual} differs from pinned {expected['sha256']}")
    rows = 0
    with path.open("r", encoding="ascii") as stream:
        for number, line in enumerate(stream, 1):
            fields = line.rstrip("\n").split(",")
            if len(fields) != 65:
                raise SystemExit(f"{path}:{number}: {len(fields)} fields instead of 65")
            if any(not field.isdigit() or len(field) > 2 for field in fields):
                raise SystemExit(f"{path}:{number}: non-integer field")
            if any(not 0 <= int(field) <= 16 for field in fields[:64]):
                raise SystemExit(f"{path}:{number}: pixel outside 0..16")
            if not 0 <= int(fields[64]) <= 9:
                raise SystemExit(f"{path}:{number}: label outside 0..9")
            rows += 1
    if rows != expected["rows"]:
        raise SystemExit(f"{path}: {rows} rows instead of {expected['rows']}")
    print(f"TABLE {name} rows={rows} sha256={actual}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache-root", type=Path, required=True,
                        help="directory holding optdigits.tra and optdigits.tes")
    parser.add_argument("--archive", type=Path,
                        help="original UCI archive; when supplied, missing tables are "
                             "extracted from it after its digest is verified")
    parser.add_argument("--verify-archive", type=Path,
                        help="verify this archive copy against the pinned digest without "
                             "extracting anything")
    args = parser.parse_args(argv)

    root: Path = args.cache_root.resolve()
    root.mkdir(parents=True, exist_ok=True)

    if args.verify_archive is not None:
        archive = args.verify_archive.resolve()
        actual = digest(archive)
        if actual != ARCHIVE_SHA256:
            raise SystemExit(f"{archive}: SHA-256 {actual} differs from pinned {ARCHIVE_SHA256}")
        print(f"ARCHIVE {archive.name} sha256={actual}")

    if args.archive is not None:
        archive = args.archive.resolve()
        actual = digest(archive)
        if actual != ARCHIVE_SHA256:
            raise SystemExit(f"{archive}: SHA-256 {actual} differs from pinned {ARCHIVE_SHA256}")
        with zipfile.ZipFile(archive) as bundle:
            for name in TABLES:
                target = root / name
                if target.exists():
                    continue
                member = bundle.read(name)
                if hashlib.sha256(member).hexdigest() != TABLES[name]["sha256"]:
                    raise SystemExit(f"{archive}:{name}: archive member digest is wrong")
                target.write_bytes(member)
        print(f"ARCHIVE {archive.name} sha256={actual} extracted={','.join(sorted(TABLES))}")

    for name in TABLES:
        verify_table(root / name, name)
    print("RECEIPT spec294-optdigits cache ready for the offline probe prepare")
    return 0


if __name__ == "__main__":
    sys.exit(main())
