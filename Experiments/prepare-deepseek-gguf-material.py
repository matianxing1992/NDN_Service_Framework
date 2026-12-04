#!/usr/bin/env python3
"""Prepare sealed DeepSeek GGUF material indexes through the native validator.

The native parser owns header/shard validation; this entry only resolves local
files, invokes the maintained tool, writes the sealed inventory/role descriptors
atomically, and reopens the inventory in a second native process. It never downloads a
model, executes inference, or claims a full-shard digest it did not compute.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

SCHEMA = "ndnsf-di-gguf-material-preparation-v1"


def fail(message):
    raise ValueError(message)


def run_tool(tool, arguments, timeout=600):
    completed = subprocess.run([str(tool), *map(str, arguments)],
                               capture_output=True, text=True, timeout=timeout,
                               check=False, env={**os.environ, "LC_ALL": "C"})
    if completed.returncode != 0:
        detail = (completed.stderr or completed.stdout).strip()[:2000]
        fail("GGUF_NATIVE_TOOL_FAILED: " + detail)
    return completed.stdout


def resolve_shards(values):
    if not values:
        fail("GGUF_SHARDS_EMPTY")
    shards = []
    seen = set()
    for raw in values:
        path = Path(raw).absolute()
        if path.is_symlink() or not path.is_file():
            fail("GGUF_SHARD_NOT_A_FILE: " + str(path))
        resolved = path.resolve(strict=True)
        if resolved in seen:
            fail("GGUF_SHARD_DUPLICATE: " + str(resolved))
        seen.add(resolved)
        shards.append(resolved)
    basenames = {}
    for shard in shards:
        if shard.name in basenames:
            fail("GGUF_SHARD_BASENAME_COLLISION: " + shard.name)
        basenames[shard.name] = shard
    return shards


def write_atomic(path, text):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=str(path.parent),
                                     prefix="." + path.name + ".", delete=False) as stream:
        temporary = Path(stream.name)
        try:
            stream.write(text)
            stream.flush()
            os.fsync(stream.fileno())
        except Exception:
            temporary.unlink(missing_ok=True)
            raise
    try:
        os.replace(temporary, path)
    except Exception:
        temporary.unlink(missing_ok=True)
        raise


def parse_json_output(tool, output, schema):
    try:
        value = json.loads(output)
    except json.JSONDecodeError as error:
        fail("GGUF_NATIVE_TOOL_JSON: " + str(error))
    if not isinstance(value, dict) or value.get("schema") != schema:
        fail("GGUF_NATIVE_TOOL_SCHEMA: " + str(schema))
    return value


def expected_shard_rows(path):
    if path is None:
        return {}
    value = json.loads(Path(path).read_text(encoding="utf-8"))
    if not isinstance(value, dict):
        fail("GGUF_EXPECTED_MANIFEST_INVALID")
    if isinstance(value.get("files"), list):
        # Accept the source-manifest.json emitted by the download recipe.
        rows = []
        for row in value["files"]:
            if not isinstance(row, dict) or not isinstance(row.get("path"), str):
                fail("GGUF_EXPECTED_MANIFEST_INVALID")
            rows.append((row["path"], row))
    else:
        rows = list(value.items())
    result = {}
    for name, row in rows:
        if (not isinstance(name, str) or not isinstance(row, dict) or
                type(row.get("bytes")) is not int or row["bytes"] < 0 or
                not isinstance(row.get("sha256"), str) or len(row["sha256"]) != 64):
            fail("GGUF_EXPECTED_MANIFEST_INVALID")
        basename = Path(name).name
        if basename in result:
            fail("GGUF_EXPECTED_SHARD_AMBIGUOUS: " + basename)
        result[basename] = row
    return result


def prepare(output, shards, tool, expected=None, timeout_seconds=None):
    output = Path(output).absolute()
    if output.exists() or output.is_symlink():
        fail("GGUF_OUTPUT_EXISTS: " + str(output))
    parent = output.parent
    if not parent.is_dir() or parent.is_symlink():
        fail("GGUF_OUTPUT_PARENT_INVALID: " + str(parent))
    tool = Path(tool).absolute()
    if tool.is_symlink() or not tool.is_file() or not os.access(tool, os.X_OK):
        fail("GGUF_NATIVE_TOOL_INVALID: " + str(tool))
    expected = expected or {}
    for shard in shards:
        row = expected.get(shard.name)
        if row is not None and shard.stat().st_size != row["bytes"]:
            fail("GGUF_SHARD_SIZE_MISMATCH: " + shard.name)

    staging = Path(tempfile.mkdtemp(prefix=".gguf-material-", dir=str(parent)))
    try:
        total_bytes = sum(shard.stat().st_size for shard in shards)
        # Large payload reads need a separate bound from header-only admission.
        timeout = timeout_seconds or max(600, total_bytes // (32 * 1024 * 1024))
        material_text = run_tool(tool, shards, timeout)
        material = parse_json_output(tool, material_text,
                                     "ndnsf-di-gguf-material-index-v2")
        if len(material.get("shards", [])) != len(shards):
            fail("GGUF_MATERIAL_SHARD_COUNT")
        by_path = {row.get("path"): row for row in material.get("shards", [])
                   if isinstance(row, dict)}
        for shard in shards:
            entry = by_path.get(str(shard))
            if entry is None:
                fail("GGUF_MATERIAL_SHARD_ENTRY_MISSING: " + shard.name)
            if expected:
                row = expected.get(shard.name)
                if row is None:
                    fail("GGUF_EXPECTED_SHARD_MISSING: " + shard.name)
                if entry.get("sha256") != "sha256:" + row["sha256"]:
                    fail("GGUF_SHARD_DIGEST_MISMATCH: " + shard.name)
        write_atomic(staging / "material-index.json", material_text)
        role_args = ["--roles-from-index", staging / "material-index.json"]
        if expected:
            # The native writer emits canonical UTF-8 followed by one newline.
            # The trusted source manifest already verified every actual shard digest.
            pin = "sha256:" + hashlib.sha256(material_text.rstrip("\n").encode("utf-8")).hexdigest()
            role_args.append(pin)
        roles_text = run_tool(tool, role_args, timeout)
        roles = parse_json_output(tool, roles_text,
                                  "ndnsf-di-gguf-role-materials-v1")
        if roles.get("blockCount") != 40 or roles.get("shardCount") != len(shards):
            fail("GGUF_ROLE_INDEX_SHAPE")
        if expected and roles.get("materialIndexDigest") != pin:
            fail("GGUF_ROLE_INDEX_DIGEST_MISMATCH")
        write_atomic(staging / "role-materials.json", roles_text)

        receipt = {
            "schema": SCHEMA,
            "tool": str(tool),
            "shards": [{"path": str(shard), "bytes": shard.stat().st_size}
                       for shard in shards],
            "materialIndex": {"file": "material-index.json",
                              "bytes": (staging / "material-index.json").stat().st_size},
            "roleMaterials": {"file": "role-materials.json",
                              "bytes": (staging / "role-materials.json").stat().st_size,
                              "blockCount": roles["blockCount"],
                              "roles": len(roles.get("roles", [])),
                              "materialIndexDigest": roles["materialIndexDigest"]},
            "fullShardDigests": "recorded-in-material-index",
            "expectedDigestVerification": "verified" if expected else "not-provided",
            "verifiedShards": len(shards),
        }
        write_atomic(staging / "preparation.json",
                     json.dumps(receipt, sort_keys=True, indent=2) + "\n")
        os.rename(staging, output)
        return receipt
    except Exception:
        shutil.rmtree(staging, ignore_errors=True)
        raise


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--native-tool", default=shutil.which("ndnsf-di-gguf-index"),
                        help="installed or built ndnsf-di-gguf-index")
    parser.add_argument("--output", required=True, type=Path,
                        help="new directory that will receive the sealed indexes")
    parser.add_argument("--shard", required=True, action="append", type=Path,
                        help="local GGUF shard path; repeat for every shard")
    parser.add_argument("--expected-manifest", type=Path,
                        help="optional {file: {bytes, sha256}} mapping or source-manifest files array")
    parser.add_argument("--timeout-seconds", type=int, default=None,
                        help="native tool timeout; defaults to bytes/32MiB/s floor")
    parser.add_argument("--plan", action="store_true",
                        help="validate inputs and tool availability without writes")
    args = parser.parse_args(argv)
    try:
        shards = resolve_shards([str(path) for path in args.shard])
        expected = expected_shard_rows(args.expected_manifest)
        tool = args.native_tool
        if not tool:
            fail("GGUF_NATIVE_TOOL_NOT_FOUND")
        tool = Path(tool).absolute()
        if tool.is_symlink() or not tool.is_file() or not os.access(tool, os.X_OK):
            fail("GGUF_NATIVE_TOOL_INVALID: " + str(tool))
        if args.plan:
            print(json.dumps({"shards": len(shards), "tool": str(tool)},
                             sort_keys=True))
            return 0
        receipt = prepare(args.output, shards, tool, expected, args.timeout_seconds)
        print(json.dumps(receipt, sort_keys=True))
        return 0
    except Exception as error:
        print(str(error), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
