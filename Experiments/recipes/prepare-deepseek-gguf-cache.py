#!/usr/bin/env python3
"""Stage and verify a prepared GGUF role cache, optionally retiring source shards.

The requester configuration is the maintained native request catalog input.  It
must already name the sealed material index, role index and metadata shard.
This helper never generates that catalog and never deletes source unless the
caller passes --delete-source after both stage verifications succeed.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time


def run(argv, *, env=None):
    result = subprocess.run(argv, env=env, capture_output=True, timeout=6 * 60 * 60)
    if result.returncode:
        sys.stderr.write(result.stderr.decode("utf-8", "replace"))
        raise SystemExit(result.returncode)
    return result.stdout


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(8 * 1024 * 1024), b""):
            digest.update(chunk)
    return "sha256:" + digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--index-tool", type=Path,
                        default=Path("/usr/local/bin/ndnsf-di-gguf-index"))
    parser.add_argument("--requester", type=Path, required=True)
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--cache-root", type=Path, required=True)
    parser.add_argument("--role", action="append", dest="roles")
    parser.add_argument("--delete-source", action="store_true")
    args = parser.parse_args()
    tool = str(args.index_tool.resolve(strict=True))
    requester = args.requester.resolve(strict=True)
    source = args.source.resolve(strict=True)
    cache = args.cache_root.resolve()
    cache.mkdir(parents=True, exist_ok=False)
    plan = json.loads(run([tool, "--pipeline-material", str(requester)]))
    declared = [row["role"] for row in plan.get("roles", [])]
    selected = args.roles or declared
    if sorted(selected) != sorted(declared):
        raise SystemExit("selected roles must equal the requester role closure")
    receipt = {
        "schema": "ndnsf-prepare-deepseek-gguf-cache-v1",
        "requester": str(requester),
        "source": str(source),
        "cacheRoot": str(cache),
        "materialIndexDigest": plan.get("materialIndexDigest"),
        "modelManifestDigest": plan.get("modelManifestDigest"),
        "roles": [],
        "startedAt": int(time.time()),
        "sourceDeleted": False,
    }
    for row in plan["roles"]:
        role = row["role"]
        if role not in selected:
            continue
        destination = cache / role
        run([tool, "--stage-pipeline-material", str(requester), role, str(source),
             str(destination)])
        staged = json.loads(run([tool, "--pipeline-material", str(requester), role,
                                 str(destination)]))
        if staged != dict(plan, roles=[row], stagedMaterialVerified=True):
            raise SystemExit("stage verification differs from the sealed plan for " + role)
        files = []
        for name in row["shards"]:
            path = destination / name
            if path.is_symlink() or not path.is_file():
                raise SystemExit("stage shard is missing or unsafe: " + str(path))
            files.append({"path": str(path), "bytes": path.stat().st_size,
                          "sha256": sha256_file(path)})
        receipt["roles"].append({
            "role": role, "layerBegin": row["layerBegin"], "layerEnd": row["layerEnd"],
            "artifactDigest": row.get("artifactDigest"), "sourceBytes": row["sourceBytes"],
            "files": files,
        })
    if args.delete_source:
        shutil.rmtree(source)
        receipt["sourceDeleted"] = True
    receipt["finishedAt"] = int(time.time())
    (cache / "prepared-cache.json").write_text(
        json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(json.dumps({"roles": [row["role"] for row in receipt["roles"]],
                      "sourceDeleted": receipt["sourceDeleted"],
                      "cacheRoot": str(cache)}, sort_keys=True))


if __name__ == "__main__":
    main()
