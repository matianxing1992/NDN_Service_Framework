#!/usr/bin/env python3
"""Stage and verify a prepared GGUF role cache, optionally retiring source shards.

The requester configuration is the maintained native request catalog input.  It
must already name the sealed material index, role index and metadata shard.
This helper never generates that catalog and never deletes source unless the
caller passes --delete-source after both stage verifications succeed.
"""
import argparse
import copy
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
    parser.add_argument("--delete-existing-source", action="store_true",
                        help="verify an existing prepared cache, then delete --source and "
                             "re-verify from a fresh process")
    args = parser.parse_args()
    tool = str(args.index_tool.resolve(strict=True))
    requester = args.requester.resolve(strict=True)
    source = args.source.resolve(strict=True)
    cache = args.cache_root.resolve()
    if args.delete_existing_source:
        if not args.delete_source:
            raise SystemExit("--delete-existing-source requires --delete-source")
        requester = cache / "requester.json"
        original = json.loads(requester.read_bytes())
        catalog = original["catalog"]
        source_config = catalog["source"]
        for key in ("gguf_material_index", "gguf_role_index", "gguf_metadata_directory"):
            candidate = Path(source_config[key]).resolve(strict=True)
            if candidate == source or source in candidate.parents:
                raise SystemExit("prepared requester reads the original source path: " + str(candidate))
        receipt_path = cache / "prepared-cache.json"
        receipt = json.loads(receipt_path.read_bytes())
        if receipt.get("sourceDeleted"):
            raise SystemExit("source is already recorded as deleted")
        plan = json.loads(run([tool, "--pipeline-material", str(requester)]))
        before = {}
        for row in plan["roles"]:
            destination = cache / row["role"]
            rechecked = json.loads(run([tool, "--pipeline-material", str(requester), row["role"],
                                        str(destination)]))
            if rechecked != dict(plan, roles=[row], stagedMaterialVerified=True):
                raise SystemExit("pre-delete cache verification differs for " + row["role"])
            before[row["role"]] = rechecked
        shutil.rmtree(source)
        for row in plan["roles"]:
            destination = cache / row["role"]
            rechecked = json.loads(run([tool, "--pipeline-material", str(requester), row["role"],
                                        str(destination)]))
            if rechecked != dict(plan, roles=[row], stagedMaterialVerified=True):
                raise SystemExit("post-delete cache verification differs for " + row["role"])
        receipt["sourceDeleted"] = True
        receipt["sourceDeletedAt"] = int(time.time())
        receipt_path.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n",
                                encoding="utf-8")
        print(json.dumps({"roles": [row["role"] for row in plan["roles"]],
                          "sourceDeleted": True, "cacheRoot": str(cache)}, sort_keys=True))
        return
    cache.mkdir(parents=True, exist_ok=False)
    original = json.loads(requester.read_bytes())
    catalog = original["catalog"]
    source_config = catalog["source"]
    metadata_directory = Path(source_config["gguf_metadata_directory"]).resolve(strict=True)
    material_index = Path(source_config["gguf_material_index"]).resolve(strict=True)
    role_index = Path(source_config["gguf_role_index"]).resolve(strict=True)
    source_root = source
    for key in ("gguf_material_index", "gguf_role_index", "gguf_metadata_directory"):
        candidate = Path(source_config[key]).resolve(strict=True)
        if candidate == source_root or source_root in candidate.parents:
            raise SystemExit("requester catalog reads the original source path; use retained "
                             "indexes and metadata under the prepared cache: " + str(candidate))
    prepared = cache / "prepared"
    prepared_metadata = prepared / "metadata"
    prepared.mkdir(parents=True)
    prepared_metadata.mkdir()
    shutil.copy2(material_index, prepared / "material-index.json")
    shutil.copy2(role_index, prepared / "role-materials.json")
    material = json.loads(material_index.read_bytes())
    metadata_shard = None
    for row in material.get("shards", []):
        if "deepseek41.block_count" in (row.get("metadata") or {}):
            metadata_shard = Path(row["path"]).name
            break
    if not metadata_shard:
        raise SystemExit("material index has no metadata shard")
    for candidate in (metadata_directory / metadata_shard, source / metadata_shard,
                      material_index.parent / metadata_shard):
        if candidate.is_file():
            shutil.copy2(candidate, prepared_metadata / metadata_shard)
            break
    else:
        raise SystemExit("metadata shard is not available for retention: " + metadata_shard)
    for name in ("tokenizer.json", "tokenizer_config.json", "config.json"):
        candidate = source / name
        if candidate.is_file() and not candidate.is_symlink():
            shutil.copy2(candidate, prepared / name)
    prepared_requester = copy.deepcopy(original)
    prepared_source = prepared_requester["catalog"]["source"]
    prepared_source["gguf_material_index"] = str(prepared / "material-index.json")
    prepared_source["gguf_role_index"] = str(prepared / "role-materials.json")
    prepared_source["gguf_metadata_directory"] = str(prepared_metadata)
    prepared_requester_path = cache / "requester.json"
    prepared_requester_path.write_text(
        json.dumps(prepared_requester, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    requester = prepared_requester_path
    plan = json.loads(run([tool, "--pipeline-material", str(requester)]))
    declared = [row["role"] for row in plan.get("roles", [])]
    selected = args.roles or declared
    if sorted(selected) != sorted(declared):
        raise SystemExit("selected roles must equal the requester role closure")
    receipt = {
        "schema": "ndnsf-prepare-deepseek-gguf-cache-v1",
        "requester": str(requester),
        "preparedRequester": str(requester),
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
        expected = []
        for row in plan["roles"]:
            destination = cache / row["role"]
            rechecked = json.loads(run([tool, "--pipeline-material", str(requester),
                                        row["role"], str(destination)]))
            if rechecked != dict(plan, roles=[row], stagedMaterialVerified=True):
                raise SystemExit("post-delete cache verification differs for " + row["role"])
            expected.append(row["role"])
        shutil.rmtree(source)
        for row in plan["roles"]:
            destination = cache / row["role"]
            rechecked = json.loads(run([tool, "--pipeline-material", str(requester),
                                        row["role"], str(destination)]))
            if rechecked != dict(plan, roles=[row], stagedMaterialVerified=True):
                raise SystemExit("post-delete cache verification differs for " + row["role"])
        receipt["sourceDeleted"] = True
    receipt["finishedAt"] = int(time.time())
    (cache / "prepared-cache.json").write_text(
        json.dumps(receipt, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    print(json.dumps({"roles": [row["role"] for row in receipt["roles"]],
                      "sourceDeleted": receipt["sourceDeleted"],
                      "cacheRoot": str(cache)}, sort_keys=True))


if __name__ == "__main__":
    main()
