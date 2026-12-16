#!/usr/bin/env python3
"""Record retained prepared-cache paths and free space after source retirement."""
import argparse
import hashlib
import json
import shutil
from pathlib import Path


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cache-root", required=True, type=Path)
    p.add_argument("--source", required=True, type=Path)
    p.add_argument("--output", required=True, type=Path)
    args = p.parse_args()
    cache = args.cache_root.resolve(strict=True)
    source = args.source
    rows = []
    total = 0
    for path in sorted(cache.rglob("*")):
        if path.is_symlink() or not path.is_file():
            continue
        size = path.stat().st_size
        total += size
        rows.append({"path": str(path), "bytes": size})
    usage = shutil.disk_usage(cache)
    report = {
        "schema": "ndnsf-spec291-retention-v1",
        "cacheRoot": str(cache),
        "source": str(source),
        "sourceExists": source.exists(),
        "cacheBytes": total,
        "cacheFiles": rows,
        "cacheFileCount": len(rows),
        "filesystem": {"totalBytes": usage.total, "usedBytes": usage.used,
                       "freeBytes": usage.free},
        "sourceRetired": not source.exists(),
    }
    args.output.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n",
                           encoding="utf-8")
    print(json.dumps({"cacheBytes": total, "sourceRetired": report["sourceRetired"],
                      "freeBytes": usage.free}, sort_keys=True))


if __name__ == "__main__":
    main()
