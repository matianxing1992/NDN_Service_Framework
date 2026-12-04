#!/usr/bin/env python3
"""Pack a locked local Qwen4 checkpoint for ONNX graph preparation."""

import argparse
from collections import defaultdict
from contextlib import ExitStack
from dataclasses import dataclass
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import struct

import onnx
from onnx import TensorProto

from model_assets import contained_file, file_digest, read_json, verify_file


INDEX_FILE = "model.safetensors.index.json"
WEIGHT_FILE = "model.onnx.data"
TABLE_FILE = "initializers.pb"
PLE_PREFIX = "model.language_model.layers.1.ple.ple_embedding.ngram_embedding"
PLE_TABLE = PLE_PREFIX + ".weight"
PLE_PART = re.compile(re.escape(PLE_PREFIX) + r"\.shard_(\d+)\.weight")
CHUNK_BYTES = 1024 * 1024
TEXT_TYPES = {
    "BF16": (TensorProto.BFLOAT16, 2),
    "F32": (TensorProto.FLOAT, 4),
    "I64": (TensorProto.INT64, 8),
    "I32": (TensorProto.INT32, 4),
}


@dataclass(frozen=True)
class TensorRange:
    shard: str
    offset: int
    length: int
    shape: tuple
    dtype: int


def checked_pairs(pairs):
    result = {}
    for name, value in pairs:
        if name in result:
            raise ValueError(f"QWEN4_DUPLICATE_TENSOR_FIELD: {name}")
        result[name] = value
    return result


def text_tensor(name):
    return name == "lm_head.weight" or name.startswith("model.language_model.")


def stat_identity(stat):
    return stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns


def read_shard(stream, filename, expected):
    prefix = stream.read(8)
    if len(prefix) != 8:
        raise ValueError(f"QWEN4_SHARD_HEADER: {filename}")
    size = struct.unpack("<Q", prefix)[0]
    if not 0 < size <= CHUNK_BYTES:
        raise ValueError(f"QWEN4_SHARD_HEADER: {filename}")
    header = stream.read(size)
    if len(header) != size:
        raise ValueError(f"QWEN4_SHARD_HEADER: {filename}")
    tensors = json.loads(header, object_pairs_hook=checked_pairs)
    tensors.pop("__metadata__", None)
    if set(tensors) != expected:
        raise ValueError(f"QWEN4_SHARD_INDEX_MISMATCH: {filename}")
    base = size + 8
    data_bytes = os.fstat(stream.fileno()).st_size - base
    ranges = {}
    ordered = []
    for name, descriptor in tensors.items():
        start, end = descriptor["data_offsets"]
        if (type(start) is not int or type(end) is not int or
                not 0 <= start <= end <= data_bytes):
            raise ValueError(f"QWEN4_SHARD_RANGE: {name}")
        ordered.append((start, end))
        if text_tensor(name):
            dims = tuple(descriptor["shape"])
            if any(type(dim) is not int or dim <= 0 for dim in dims):
                raise ValueError(f"QWEN4_TENSOR_SHAPE: {name}")
            if descriptor["dtype"] not in TEXT_TYPES:
                raise ValueError(f"QWEN4_TENSOR_DTYPE: {name}")
            dtype, width = TEXT_TYPES[descriptor["dtype"]]
            if math.prod(dims) * width != end - start:
                raise ValueError(f"QWEN4_TENSOR_LENGTH: {name}")
            ranges[name] = TensorRange(filename, base + start, end - start, dims, dtype)
    cursor = 0
    for start, end in sorted(ordered):
        if start != cursor:
            raise ValueError(f"QWEN4_SHARD_RANGE: {filename}")
        cursor = end
    if cursor != data_bytes:
        raise ValueError(f"QWEN4_SHARD_LENGTH: {filename}")
    return ranges, data_bytes


def initializer_groups(ranges):
    ple = {}
    regular = []
    for name, span in sorted(ranges.items()):
        match = PLE_PART.fullmatch(name)
        if match:
            part = int(match[1])
            if match[1] != str(part):
                raise ValueError(f"QWEN4_PLE_PART_NUMBER: {name}")
            ple[part] = span
        else:
            regular.append((name, span.shape, (span,)))
    if PLE_TABLE in ranges or set(ple) != set(range(128)):
        raise ValueError("QWEN4_PLE_SHARD_SET")
    first = ple[0]
    if (len(first.shape) != 2 or any(span.shape != first.shape or
            span.dtype != TensorProto.BFLOAT16 for span in ple.values())):
        raise ValueError("QWEN4_PLE_SHARD_GEOMETRY")
    rows, columns = first.shape
    regular.append((PLE_TABLE, (128 * rows, columns), tuple(ple[i] for i in range(128))))
    return regular


def pack_checkpoint(source, lock_file, output):
    lock = read_json(lock_file)
    if not re.fullmatch(r"[0-9a-f]{40}", lock["revision"]):
        raise ValueError("QWEN4_SOURCE_REVISION")
    files = lock["files"]
    if any(name != row["path"] or name != Path(name).name for name, row in files.items()):
        raise ValueError("QWEN4_SOURCE_FILENAME")
    index_path = verify_file(source, files[INDEX_FILE])
    index = read_json(index_path)
    expected = defaultdict(set)
    for name, filename in index["weight_map"].items():
        if not isinstance(filename, str) or not filename.endswith(".safetensors"):
            raise ValueError(f"QWEN4_INDEX_SHARD: {name}")
        expected[filename].add(name)
    if set(files) != set(expected) | {INDEX_FILE}:
        raise ValueError("QWEN4_SOURCE_LOCK_SHARD_SET")

    # Check completeness up front, before hashing a potentially large snapshot.
    for name in expected:
        path = contained_file(source, name)
        if path.stat().st_size != files[name]["bytes"]:
            raise ValueError(f"QWEN4_SOURCE_SIZE: {name}")

    with ExitStack() as stack:
        streams, identities, ranges = {}, {}, {}
        source_bytes = 0
        for name in sorted(expected):
            path = source / name
            identity = stat_identity(path.stat())
            path = verify_file(source, files[name])
            stream = stack.enter_context(path.open("rb"))
            if stat_identity(os.fstat(stream.fileno())) != identity:
                raise ValueError(f"QWEN4_SOURCE_CHANGED: {name}")
            streams[name], identities[name] = stream, identity
            shard_ranges, shard_bytes = read_shard(stream, name, expected[name])
            ranges.update(shard_ranges)
            source_bytes += shard_bytes
        if source_bytes != index["metadata"]["total_size"]:
            raise ValueError("QWEN4_INDEX_TOTAL_SIZE")
        if "lm_head.weight" not in ranges:
            raise ValueError("QWEN4_MISSING_LM_HEAD")
        groups = initializer_groups(ranges)
        output.mkdir(mode=0o700)
        try:
            table, assets = write_material(groups, streams, output)
            for name, stream in streams.items():
                if stat_identity(os.fstat(stream.fileno())) != identities[name]:
                    raise ValueError(f"QWEN4_SOURCE_CHANGED: {name}")
            # A completed table advertises the sidecar only after all ranges have been verified.
            (output / TABLE_FILE).write_bytes(table)
            return {"revision": lock["revision"], "sourceLockSha256": file_digest(lock_file),
                    "initializers": len(groups), "files": assets}
        except BaseException:
            shutil.rmtree(output)
            raise


def write_material(groups, streams, output):
    table = onnx.GraphProto(name="qwen4-external-initializers")
    digest = hashlib.sha256()
    with (output / WEIGHT_FILE).open("xb") as sidecar:
        for name, shape, ranges in groups:
            start = sidecar.tell()
            for span in ranges:
                stream = streams[span.shard]
                stream.seek(span.offset)
                remaining = span.length
                while remaining:
                    limit = min(CHUNK_BYTES, remaining)
                    block = stream.read(limit)
                    if len(block) != limit:
                        raise ValueError(f"QWEN4_SOURCE_SHORT_READ: {name}")
                    sidecar.write(block)
                    digest.update(block)
                    remaining -= limit
            tensor = table.initializer.add(name=name, dims=shape, data_type=ranges[0].dtype,
                                           data_location=TensorProto.EXTERNAL)
            for key, value in (("location", WEIGHT_FILE), ("offset", start),
                               ("length", sidecar.tell() - start)):
                tensor.external_data.add(key=key, value=str(value))

    table_bytes = table.SerializeToString(deterministic=True)
    assets = {
        "canonicalWeights": {"path": WEIGHT_FILE, "bytes": (output / WEIGHT_FILE).stat().st_size,
                             "sha256": digest.hexdigest()},
        "initializerTable": {"path": TABLE_FILE, "bytes": len(table_bytes),
                             "sha256": hashlib.sha256(table_bytes).hexdigest()},
    }
    return table_bytes, assets


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="local safetensors snapshot")
    parser.add_argument("--lock", type=Path, required=True, help="trusted revision and file hashes")
    parser.add_argument("--output", type=Path, required=True, help="new output directory")
    args = parser.parse_args()
    try:
        result = pack_checkpoint(args.source, args.lock, args.output)
    except (ValueError, TypeError, OSError, KeyError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
