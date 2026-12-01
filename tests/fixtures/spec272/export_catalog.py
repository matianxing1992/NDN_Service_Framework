#!/usr/bin/env python3
"""Export the frozen Spec272 DeepSeek-V4.1 toy as production deployment inputs.

The T01 fixture in this directory is an offline numerical fixture: three inline
stateful ONNX exports (``full``/``role0``/``role1``) plus ``facts.json``.  T03
installs the maintained native stack and runs ``ndnsf-di cluster`` through
``Experiments/prepare-native-deployment.py --local-profile-file``, which needs
the *production* native request catalog (``ndnsf-di-native-request-catalog-v1``)
and a local deployment profile (``ndnsf-experiment-local-profile-v1``).

This script derives those offline inputs without touching the generator, the
independent reference or C++ sources:

  * ``deepseek_v41_toy_source_t03.onnx`` -- the **one** canonical source graph
    both layouts are cut from.  The T01 fixture exports the whole model and the
    two role-local stage graphs separately; this source joins the two stage
    graphs into one original model (shared request input, one stage handoff
    tensor, one shared Engram tail state expressed as an explicit cross-role
    epoch tensor, no duplicated weights, dead graph-local tensors pruned).  The
    FULL layout takes the whole graph as its single role; the pipeline layout
    takes the two layer intervals as its two roles.  Both catalogs therefore
    commit to the same canonical graph digest, the same canonical initializer
    digest and the same sealed package manifest digest, while each seals its
    own layout/role prepared receipts.
  * ``catalog-full.json`` / ``catalog-pp.json`` -- versioned
    ``DEEPSEEK_V41`` native request catalogs (facts section, explicit
    ``node_mapping`` ownership, state tables, recipe, publication, splitter).
  * ``local-profile-full.json`` / ``local-profile-pp.json`` -- local profile
    with host platform, per-role Providers, two frozen turns and the exact
    digest-bound asset recipe/manifest/generation options.
  * ``asset-recipe.json`` / ``asset-manifest.json`` -- one sealed
    ``ndnsf-model-assets-v1`` package shared by both layouts and consumed by
    ``Experiments/model_assets.py::validate_manifest``.
  * ``tokenizer.json`` -- a real, tiny stand-in tokenizer object; the host only
    commits to its sha256 (it never re-renders text for a frozen-token local
    profile) but the file must exist and hash stably.
  * ``catalog-files.json`` -- sidecar that maps every committed digest back to
    the generated file that produced it (used by ``check_catalog.py``).
  * ``local-profile-pp-minindn.json`` -- optional MiniNDN projection of the PP
    profile, emitted only with ``--minindn-topology <file>``. It keeps the two
    frozen turns and binds the two Providers to ``provider0``/``provider1`` on
    the committed four-host topology; the host profiles are unchanged.

Three source-shape facts are imposed by the maintained consumers, not invented
here:

 1. The host projection always encodes the request tensor bundle with the
    tensor name ``input_ids`` (``encode_native_input_bundle``) and the native
    DeepSeek generation gate requires that name to equal the sealed graph input
    (``facts.generation.tokenInputName``), so the canonical source declares
    ``input_ids``.
 2. The generic ONNX runner has no dead-declaration pass-through (see the T02
    note in tasks.md).  The maintained exporter declares one window cursor per
    layer but the graph consumes only the first cursor of each role interval,
    so the canonical source drops exactly those unconsumed input *declarations*
    (no node, initializer, output or arithmetic change).
 3. The catalog source keeps its initializers inline.  The native ONNX reader
    derives the canonical initializer content identity from the graph bytes and
    a catalog without a pinned ``initializer_file`` declares exactly that; the
    host preparation then never hands any actor a second initializer object.
    This matters beyond convenience: the Provider assembles a role model from
    the published material, and ONNX Runtime refuses shape inference over
    external tensors that carry constant Slice/Reshape values ("Cannot parse
    data from external tensors"), so an externalized source makes the assembled
    role unloadable.  A normalized initializer artifact is still committed for
    the sealed asset package identity, but the catalog does not pin it.

Everything is deterministic: no timestamps, no randomness, and every digest is
recomputed from the bytes this script writes.  Canonical graph/initializer
identities replicate the maintained Python reference
``ndnsf_distributed_inference/adapters/onnx/graph.py::canonical_onnx_identity``
(itself the parity partner of the C++ ``graphFactsJson`` /
``initializerContentJson``).
"""

from __future__ import annotations

import argparse
from bisect import bisect_right
import hashlib
import json
import sys
from pathlib import Path

import numpy as np
import onnx
from onnx import TensorProto, numpy_helper

HERE = Path(__file__).resolve().parent
DEFAULT_GENERATED = HERE / "generated"

# ---------------------------------------------------------------------------
# Frozen identities of the T01 export
# ---------------------------------------------------------------------------

MODEL_NAME = "spec272-deepseek-v41-toy"
REVISION = "1bae0e1088993b9b82de08f59de5be5a34e42170"
TOY_VERSION = "spec272.deepseek-v41-toy/1"
SEED = 2721017

FULL_ROLE = "/deepseek/toy/pipeline/full"
ROLE0 = "/deepseek/toy/stage/0"
ROLE1 = "/deepseek/toy/stage/1"

TOKEN_INPUT = "input_ids"
VOCABULARY_SIZE = 64
EOS_TOKEN_IDS = [1]
MAX_CONTEXT_TOKENS = 32
HIDDEN_SIZE = 64
LAYER_COUNT = 8
ENGRAM_LAYERS = [1, 4]
ENGRAM_LAYOUT = "engram-token-prefix-v1"
ENGRAM_TAIL_CAPACITY = 4
LEGAL_WHOLE_LAYER_CUTS = [4]
PIPELINE_CUT = 4
CROSS_GROUP_CUT = 2
MAX_NEW_TOKENS = {"main": 4, "short": 3}
PROMPT_TOKENS = [0, 3, 7, 11, 19, 23, 5]
SHORT_PROMPT_TOKENS = [0]
GENERATION_IDS = ["0123456789abcdef0123456789abcdef",
                  "fedcba9876543210fedcba9876543210"]

#: The FULL toy deployment is the Spec272 tensor-level oracle target: the
#: Provider captures complete epoch state plus the named graph outputs the
#: independent reference compares.  The result head is named ``logits`` in the
#: canonical source; the stage handoff keeps the consuming role's input name.
#: Every per-layer window cursor the independent reference exports as state is
#: recorded as a named output; the two live cursors are additionally covered by
#: the complete state capture.  The cap bounds one request well above the
#: measured capture (189 KB) while rejecting an unbounded stream.
ORACLE_CAPTURE_LOGITS_OUTPUTS = (
    "logits", "role1.epoch_input.h", "role1.epoch_input.pre_mix",
    "role0.layer0.window_cursor.next", "role1.layer4.window_cursor.next",
    "role0.layer1.window_cursor.next", "role0.layer2.window_cursor.next",
    "role0.layer3.window_cursor.next", "role1.layer5.window_cursor.next",
    "role1.layer6.window_cursor.next", "role1.layer7.window_cursor.next",
)
#: The two-Provider pipeline deployment compares the same frozen state and
#: output tensors, but each Provider produces only its own stage's ports.  The
#: reference exports the embedding stage boundary from ``role0`` and the head
#: from ``role1``; the crossing Engram-tail epoch tensor travels through the
#: sealed dependency frontier and is not part of the independent tensor
#: reference.  The assembled egress artifact exposes the head as ``logits``.
ORACLE_CAPTURE_ROLE_OUTPUTS = {
    ROLE0: (
        # The canonical source names the handoff with the consuming role's
        # input name, so that is the output name the first Provider's assembled
        # artifact exposes and the capture must record.
        "role1.epoch_input.h", "role1.epoch_input.pre_mix",
        "role0.layer0.window_cursor.next",
        "role0.layer1.window_cursor.next", "role0.layer2.window_cursor.next",
        "role0.layer3.window_cursor.next",
    ),
    ROLE1: (
        "logits",
        "role1.layer4.window_cursor.next",
        "role1.layer5.window_cursor.next", "role1.layer6.window_cursor.next",
        "role1.layer7.window_cursor.next",
    ),
}
ORACLE_CAPTURE_MAX_REQUEST_BYTES = 32 << 20

#: Tokenizer placeholder: a real object the native Rust tokenizer engine
#: admits.  The local profile never tokenizes text (turns carry frozen token
#: ids), but the Provider still constructs the digest-bound engine and decodes
#: the generated token ids for its streaming text receipt, so this must be a
#: genuine ``tokenizer.json``:
#:
#:  * ``added_tokens`` stays empty because the engine requires the complete
#:    added-token record (``single_word``/``lstrip``/``rstrip``/``normalized``
#:    /``special``); an empty list is the smallest valid form.
#:  * a ``WordLevel`` model with a null decoder is one of the two shapes the
#:    bridge admits for stable text (the other is WordPiece), and decode is
#:    plain concatenation, so per-token prefixes stay stable.
#:  * the vocabulary covers the whole toy vocabulary ``[0, VOCABULARY_SIZE)``;
#:    the engine rejects decoding an id it has no token for, and the toy model
#:    can emit any of those ids.
#:  * no unknown top-level keys: the pinned engine rejects them.
TOKENIZER_OBJECT = {
    "version": "1.0",
    "truncation": None,
    "padding": None,
    "added_tokens": [],
    "normalizer": None,
    "pre_tokenizer": {"type": "Whitespace"},
    "post_processor": None,
    "decoder": None,
    "model": {
        "type": "WordLevel",
        "vocab": {"[UNK]": 0, **{"token-" + str(index): index
                                 for index in range(1, VOCABULARY_SIZE)}},
        "unk_token": "[UNK]",
    },
}

# adapter identity: every digest is a commitment to its schema domain, the
# descriptor itself is the SDK JSON consumed by the native catalog.
ADAPTER = {
    "name": "deepseek-v41",
    "version": "1",
    "state_digest": None,          # filled below from a stable domain string
    "abi": "deepseek-v41-onnxruntime-cpu-v1",
    "model_formats": ["onnx"],
    "tasks": ["text-generation"],
    "backends": ["onnxruntime"],
    "precisions": ["fp32"],
    "input_schema_digest": None,
    "options_schema_digest": None,
    "result_schema_digest": None,
    "graph_schema_digest": None,
    "split_schema_digest": None,
    "state_schema_digest": None,
    "graph_inspectable": True,
    "splittable": True,
    "deterministic_analysis": True,
}

ADAPTER_SCHEMA_DOMAINS = {
    "state_digest": "spec272/deepseek-v41/adapter/state/v1",
    "input_schema_digest": "spec272/deepseek-v41/adapter/input-schema/v1",
    "options_schema_digest": "spec272/deepseek-v41/adapter/options-schema/v1",
    "result_schema_digest": "spec272/deepseek-v41/adapter/result-schema/v1",
    "graph_schema_digest": "spec272/deepseek-v41/adapter/graph-schema/v1",
    "split_schema_digest": "spec272/deepseek-v41/adapter/split-schema/v1",
    "state_schema_digest": "spec272/deepseek-v41/adapter/state-schema/v1",
}

RECIPE_MAX_SOURCE_BYTES = 16 << 20
# The maintained publisher reserves 8x the material-manifest bytes and 16x the
# material-receipt bytes against this declared assembly budget.  The toy FULL
# graph is a whole-region layout whose material lists one payload per ONNX node
# (7056 nodes), so its receipt is ~4.4 MB and that reservation is ~85 MB: the
# generic 32 MiB assembly budget would reject the model before publication.
RECIPE_MAX_ASSEMBLED_BYTES = 128 << 20
RECIPE_MAX_NODES = 16384
MAX_PAYLOAD_BYTES = 1 << 20
PUBLICATION_MAX_BYTES = 64 << 20

BUDGETS = {
    "maxPreparedBytes": 1 << 30,
    "conversationRetentionMs": 600000,
    "requestTimeoutMs": 300000,
    "permissionWaitMs": 30000,
    "noProgressMs": 30000,
    "publicationMarginBytes": 1 << 20,
    "storageBytes": 1 << 30,
    "bootstrapMs": 60000,
    "largeDataImsLimit": 64,
}

RESOURCE_PROFILE = {
    "backends": ["onnxruntime"],
    "weight_bytes": 8 << 20,
    "workspace_bytes": 128 << 20,
    "kv_bytes": 1 << 20,
    "activation_bytes": 64 << 20,
    "transient_bytes": 0,
    "safety_margin": 1.1,
}

# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def digest(data: bytes) -> str:
    return "sha256:" + sha256_hex(data)


def digest_text(text: str) -> str:
    return digest(text.encode("utf-8"))


def file_sha256(path: Path) -> str:
    return sha256_hex(path.read_bytes())


def file_digest(path: Path) -> str:
    return "sha256:" + file_sha256(path)


def canonical_json(value) -> str:
    """Canonical JSON of the native project (sorted keys, compact, ASCII)."""
    return json.dumps(value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=True)


def canonical_digest(value) -> str:
    return digest_text(canonical_json(value))


def file_row(path: Path, generated: Path) -> dict:
    """``verify_file`` row of the host asset package (path relative to dir)."""
    relative = path.relative_to(generated).as_posix()
    return {"path": relative, "bytes": path.stat().st_size,
            "sha256": file_sha256(path)}


def read_json(path: Path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path: Path, value) -> None:
    path.write_text(json.dumps(value, indent=2, sort_keys=False) + "\n",
                    encoding="utf-8")


def write_bytes(path: Path, data: bytes) -> None:
    path.write_bytes(data)


# ---------------------------------------------------------------------------
# Canonical ONNX identity (parity with the maintained Python reference and the
# C++ graphFactsJson/initializerContentJson composition)
# ---------------------------------------------------------------------------

#: ONNX TensorProto enum -> canonical dtype label (frozen literal strings).
_CAST_DTYPE_LABELS = {
    TensorProto.FLOAT: "float32",
    TensorProto.UINT8: "uint8",
    TensorProto.INT8: "int8",
    TensorProto.UINT16: "uint16",
    TensorProto.INT16: "int16",
    TensorProto.INT32: "int32",
    TensorProto.INT64: "int64",
    TensorProto.STRING: "string",
    TensorProto.BOOL: "bool",
    TensorProto.FLOAT16: "float16",
    TensorProto.DOUBLE: "float64",
    TensorProto.UINT32: "uint32",
    TensorProto.UINT64: "uint64",
    TensorProto.COMPLEX64: "complex64",
    TensorProto.COMPLEX128: "complex128",
    TensorProto.BFLOAT16: "(numpy.uint16, [('bfloat16', '<u2')])",
    TensorProto.FLOAT8E4M3FN: "(numpy.uint8, [('e4m3fn', 'u1')])",
    TensorProto.FLOAT8E4M3FNUZ: "(numpy.uint8, [('e4m3fnuz', 'u1')])",
    TensorProto.FLOAT8E5M2: "(numpy.uint8, [('e5m2', 'u1')])",
    TensorProto.FLOAT8E5M2FNUZ: "(numpy.uint8, [('e5m2fnuz', 'u1')])",
    TensorProto.UINT4: "(numpy.uint8, [('uint4', 'u1')])",
    TensorProto.INT4: "(numpy.int8, [('int4', 'i1')])",
}

_NA_BYTE_ORDER = {
    TensorProto.UINT8, TensorProto.INT8, TensorProto.BOOL, TensorProto.STRING,
    TensorProto.FLOAT8E4M3FN, TensorProto.FLOAT8E4M3FNUZ,
    TensorProto.FLOAT8E5M2, TensorProto.FLOAT8E5M2FNUZ,
    TensorProto.UINT4, TensorProto.INT4,
}

#: dtype -> (wire width, packed nibble).  Kept independent of NumPy so the
#: identity does not depend on the installed ONNX/NumPy dtype mapping.
_WIRE_WIDTH = {
    TensorProto.FLOAT: 4, TensorProto.INT32: 4, TensorProto.UINT32: 4,
    TensorProto.DOUBLE: 8, TensorProto.INT64: 8, TensorProto.UINT64: 8,
    TensorProto.UINT16: 2, TensorProto.INT16: 2, TensorProto.FLOAT16: 2,
    TensorProto.BFLOAT16: 2, TensorProto.COMPLEX64: 8,
    TensorProto.COMPLEX128: 16, TensorProto.FLOAT8E4M3FN: 1,
    TensorProto.FLOAT8E4M3FNUZ: 1, TensorProto.FLOAT8E5M2: 1,
    TensorProto.FLOAT8E5M2FNUZ: 1, TensorProto.UINT8: 1, TensorProto.INT8: 1,
    TensorProto.BOOL: 1, TensorProto.UINT4: 0, TensorProto.INT4: 0,
}


def _proto_hex(value) -> str:
    try:
        wire = value.SerializeToString(deterministic=True)
    except TypeError:  # pragma: no cover - old protobuf
        wire = value.SerializeToString()
    return wire.hex()


def _element_count(dims) -> int:
    count = 1
    for dimension in dims:
        count *= int(dimension)
    return count


def _external_tensor_bytes(initializer, base: Path, external_data_helper):
    """Read the authenticated external range of one tensor (no caches)."""
    metadata = {}
    for entry in initializer.external_data:
        metadata[str(entry.key)] = str(entry.value)
    location = metadata.get("location", "")
    if not location or "\x00" in location:
        raise ValueError("invalid external tensor location")
    relative = Path(location)
    if relative.is_absolute() or ".." in relative.parts:
        raise ValueError("external tensor location escapes its source root")
    payload_path = (base / relative).resolve()
    payload_path.relative_to(base.resolve())
    shape = tuple(int(value) for value in initializer.dims)
    count = _element_count(shape)
    dtype = int(initializer.data_type)
    if dtype not in _WIRE_WIDTH:
        raise ValueError("unsupported external tensor data type")
    width = _WIRE_WIDTH[dtype]
    expected = (count + 1) // 2 if width == 0 else count * width
    offset = int(metadata.get("offset", "0") or 0)
    declared = int(metadata.get("length", "0") or 0)
    with payload_path.open("rb") as source:
        source.seek(0, 2)
        size = source.tell()
        if offset < 0 or offset > size:
            raise ValueError("invalid external tensor offset")
        length = declared or (size - offset)
        if length != expected or offset + length > size:
            raise ValueError("external tensor byte length mismatch")
        source.seek(offset)
        content = source.read(length)
    if width == 0:
        # INT4/UINT4 pack two nibbles per byte; the canonical layout expands
        # one (sign-extended INT4) byte per element, low nibble first.
        expanded = bytearray()
        signed = dtype == TensorProto.INT4
        for index in range(count):
            packed = content[index // 2]
            nibble = packed & 0x0F if index % 2 == 0 else packed >> 4
            if signed and nibble & 0x08:
                nibble -= 16
            expanded.append(nibble & 0xFF)
        content = bytes(expanded)
    return dtype, shape, content


def canonical_onnx_identity(path: Path) -> dict:
    """Graph and initializer identity of one ONNX file (external aware)."""
    path = Path(path)
    model = onnx.load(str(path), load_external_data=False)
    content_to_names: dict[str, list[str]] = {}
    tensor_index: list[dict] = []
    for initializer in sorted(model.graph.initializer, key=lambda item: item.name):
        if not initializer.name:
            raise ValueError("ONNX initializer has no stable tensor name")
        external = initializer.data_location == TensorProto.EXTERNAL
        if external:
            data_type, shape, content = _external_tensor_bytes(
                initializer, path.parent, None)
            dtype_name = _CAST_DTYPE_LABELS[data_type]
            byte_order = "na" if data_type in _NA_BYTE_ORDER else "little"
            byte_length = len(content)
        else:
            array = np.asarray(numpy_helper.to_array(initializer))
            if array.dtype.byteorder == ">" or (
                    array.dtype.byteorder == "=" and not np.little_endian):
                array = array.byteswap().view(array.dtype.newbyteorder("<"))
            array = np.ascontiguousarray(array)
            content = array.tobytes(order="C")
            dtype_name = str(array.dtype.newbyteorder("<"))
            # TensorProto.dims is authoritative (a dims-less typed tensor is a
            # scalar, not shape [1]).
            shape = tuple(int(value) for value in initializer.dims)
            byte_length = int(array.nbytes)
            byte_order = "little" if array.dtype.itemsize > 1 else "na"
        content_digest = digest(content)
        content_to_names.setdefault(content_digest, []).append(initializer.name)
        tensor_index.append({
            "tensorName": initializer.name,
            "dtype": dtype_name,
            "shape": list(shape),
            "byteOrder": byte_order,
            "contentDigest": content_digest,
            "byteLength": byte_length,
        })
    for item in tensor_index:
        aliases = sorted(content_to_names[item["contentDigest"]])
        item["sharedReference"] = aliases[0] if len(aliases) > 1 else ""

    opsets = sorted(
        ({"domain": str(item.domain), "version": int(item.version)}
         for item in model.opset_import),
        key=lambda item: (item["domain"], item["version"]))
    nodes = [{
        "index": index,
        "domain": str(node.domain),
        "opType": str(node.op_type),
        "inputs": list(node.input),
        "outputs": list(node.output),
        "attributes": [
            {"name": attribute.name, "wire": _proto_hex(attribute)}
            for attribute in sorted(node.attribute, key=lambda item: item.name)
        ],
    } for index, node in enumerate(model.graph.node)]
    values = {
        "inputs": [_proto_hex(item) for item in model.graph.input],
        "outputs": [_proto_hex(item) for item in model.graph.output],
        "valueInfo": sorted(_proto_hex(item) for item in model.graph.value_info),
    }
    initializer_layout = [
        {key: value for key, value in item.items() if key != "contentDigest"}
        for item in tensor_index
    ]
    graph_facts = {
        "irVersion": int(model.ir_version),
        "opsets": opsets,
        "nodes": nodes,
        "values": values,
        "initializerLayout": initializer_layout,
        "functions": sorted(_proto_hex(item) for item in model.functions),
    }
    initializer_facts = [
        {"tensorName": item["tensorName"], "contentDigest": item["contentDigest"]}
        for item in tensor_index
    ]
    return {
        "graph_digest": digest_text(canonical_json(graph_facts)),
        "initializer_digest": digest_text(canonical_json(initializer_facts)),
        "tensor_index": tensor_index,
    }


# ---------------------------------------------------------------------------
# ONNX derivations: one canonical source graph, external data, canonical facts
# ---------------------------------------------------------------------------


#: One canonical source graph and its one normalized initializer object.
CANONICAL_SOURCE_FILE = "deepseek_v41_toy_source_t03.onnx"
CANONICAL_EXTERNAL_FILE = "deepseek_v41_toy_source_t03_ext.onnx"
CANONICAL_DATA_FILE = "deepseek_v41_toy_source_t03_ext.data"

#: One stage handoff and one shared Engram tail in the canonical source graph.
EPOCH_H = "role1.epoch_input.h"
EPOCH_PRE_MIX = "role1.epoch_input.pre_mix"
ENGRAM_EPOCH = "role1.engram_tail.epoch"
SHARED_ENGRAM_TAIL = "role0.engram_tail"
SHARED_ENGRAM_TAIL_NEXT = SHARED_ENGRAM_TAIL + ".next"


def rename_tensor(model, old: str, new: str) -> None:
    graph = model.graph
    for value in graph.input:
        if value.name == old:
            value.name = new
    for value in graph.output:
        if value.name == old:
            value.name = new
    for node in graph.node:
        for index, name in enumerate(node.input):
            if name == old:
                node.input[index] = new
        for index, name in enumerate(node.output):
            if name == old:
                node.output[index] = new


def drop_unconsumed_inputs(model) -> list[str]:
    """Drop graph-input declarations the frozen graph never consumes.

    Mirrors the T02 qualification note: the exporter declares one window cursor
    per layer but only the first layer of each role export consumes it.  No
    node, initializer, output or arithmetic changes.
    """
    consumers: dict[str, int] = {}
    for node in model.graph.node:
        for name in node.input:
            consumers[name] = consumers.get(name, 0) + 1
    dropped = []
    kept = []
    for value in model.graph.input:
        if consumers.get(value.name, 0) == 0:
            dropped.append(value.name)
        else:
            kept.append(value)
    if dropped:
        del model.graph.input[:]
        model.graph.input.extend(kept)
    return dropped


def prune_dead_nodes(model) -> list[str]:
    """Remove nodes and initializers no graph output depends on.

    The role exports contain graph-local dead tensors (for example the second
    sequence slice of the shared Engram tail, and per-layer candidate helpers a
    role never exposes).  They have no consumer and no effect on any output;
    removing them keeps the one canonical source graph minimal without touching
    any arithmetic or weight.
    """
    produced: dict[str, int] = {}
    for index, node in enumerate(model.graph.node):
        for output in node.output:
            if output:
                produced.setdefault(output, index)
    alive: set[int] = set()
    pending = [value.name for value in model.graph.output]
    while pending:
        tensor = pending.pop()
        producer = produced.get(tensor)
        if producer is None or producer in alive:
            continue
        alive.add(producer)
        pending.extend(model.graph.node[producer].input)
    dropped = [node.name or ("#" + str(index)) for index, node in
               enumerate(model.graph.node) if index not in alive]
    kept = [node for index, node in enumerate(model.graph.node) if index in alive]
    del model.graph.node[:]
    model.graph.node.extend(kept)
    used = set()
    for node in model.graph.node:
        used.update(name for name in node.input if name)
    for value in list(model.graph.input) + list(model.graph.output):
        used.add(value.name)
    kept_initializers = [tensor for tensor in model.graph.initializer
                         if tensor.name in used]
    del model.graph.initializer[:]
    model.graph.initializer.extend(kept_initializers)
    return dropped


def ends_with(value: str, suffix: str) -> bool:
    return value.endswith(suffix)


def output_owner_layer(name: str, layer_begin: int, layer_end: int,
                       lowest_engram: int) -> int:
    marker = name.find(".layer")
    if marker != -1:
        digits = name[marker + len(".layer"):]
        matched = ""
        for character in digits:
            if character.isdigit():
                matched += character
            else:
                break
        return int(matched)
    diag = name.find(".diag.L")
    if diag != -1:
        digits = name[diag + len(".diag.L"):]
        matched = ""
        for character in digits:
            if character.isdigit():
                matched += character
            else:
                break
        return int(matched)
    if ends_with(name, "engram_tail.next"):
        return lowest_engram
    if "epoch_output." in name or "epoch_input." in name:
        return layer_end - 1
    if ends_with(name, "logits"):
        return layer_end - 1
    raise ValueError("cannot derive the owning layer of graph output '" + name + "'")


def role_ownership(model, layer_begin: int, layer_end: int,
                   lowest_engram: int):
    """Explicit semantic node ownership of one exported role artifact.

    The maintained exporter appends every state-successor ``Identity`` at the
    graph tail, so ordinal order alone cannot express layer ownership.  The
    owner is derived from the output tensor names and per-layer producer
    anchors, exactly like the native catalog validation
    (``checkedSemanticNodes``) expects.
    """
    graph = model.graph
    producer: dict[str, int] = {}
    for index, node in enumerate(graph.node):
        for output in node.output:
            if output:
                producer.setdefault(output, index)
    outputs = {value.name for value in graph.output}
    output_owner: dict[int, int] = {}
    anchor_max: dict[int, int] = {}
    first_tail = None
    for index, node in enumerate(graph.node):
        if node.op_type != "Identity" or len(node.output) != 1:
            continue
        if node.output[0] not in outputs:
            continue
        owner = output_owner_layer(node.output[0], layer_begin, layer_end,
                                   lowest_engram)
        if owner < layer_begin or owner >= layer_end:
            raise ValueError("graph output '" + node.output[0] +
                             "' maps to a foreign layer")
        output_owner[index] = owner
        first_tail = index if first_tail is None else min(first_tail, index)
        if len(node.input) != 1:
            raise ValueError("tail output Identity has no single input")
        if node.input[0] not in producer:
            raise ValueError("graph output '" + node.output[0] +
                             "' input has no producer node")
        anchor = anchor_max.get(owner, 0)
        anchor = max(anchor, producer[node.input[0]], index)
        anchor_max[owner] = anchor
    if first_tail is None:
        raise ValueError("role artifact has no graph-output Identity node")
    anchors = {}
    for layer in range(layer_begin, layer_end):
        if layer not in anchor_max:
            raise ValueError("layer has no observable output anchor")
        anchors[layer] = anchor_max[layer]
    layer_by_ordinal: dict[int, int] = {}
    ordered_anchors = [anchors[layer] for layer in range(layer_begin, layer_end)]
    for ordinal in range(first_tail):
        owner = None
        for index, anchor in enumerate(ordered_anchors):
            if ordinal <= anchor:
                owner = layer_begin + index
                break
        if owner is None:
            owner = layer_end - 1
        layer_by_ordinal[ordinal] = owner
    for ordinal, owner in output_owner.items():
        if ordinal < first_tail:
            raise ValueError("tail output Identity is not at the graph tail")
        layer_by_ordinal[ordinal] = owner
    ordinals_by_layer = [[] for _ in range(layer_end - layer_begin)]
    for ordinal in sorted(layer_by_ordinal):
        ordinals_by_layer[layer_by_ordinal[ordinal] - layer_begin].append(ordinal)
    return ordinals_by_layer


def recorded_role_owners(generated: Path, reference: dict) -> dict[str, dict[str, int]]:
    """Recover exact build-time layer ownership without changing the frozen ONNX exports."""
    from generate_deepseek_v41_toy import (
        WeightStore, artifact_specs, build_artifact, build_fixed_arrays, weight_specs,
    )

    specs = weight_specs()
    store = WeightStore(specs, build_fixed_arrays(specs))
    roles = {}
    for artifact in artifact_specs():
        role = artifact["id"]
        if role == "full":
            continue
        starts = []
        model, _ = build_artifact(artifact, store, layer_starts=starts,
                                  parallel=reference.get("parallel_layout", "none"))
        path = generated / reference["artifacts"][role]["file"]
        if file_sha256(path) != sha256_hex(model.SerializeToString()):
            raise ValueError(f"{role} layer ownership does not match the frozen ONNX bytes")

        begin, end = artifact["layers"]
        outputs = {value.name for value in model.graph.output}
        owners = {}
        for ordinal, node in enumerate(model.graph.node):
            if len(node.output) == 1 and node.output[0] in outputs:
                layer = output_owner_layer(node.output[0], begin, end,
                                           artifact["engram_layers"][0])
            else:
                layer = begin + max(0, bisect_right(starts, ordinal) - 1)
            if not node.name or node.name in owners or not begin <= layer < end:
                raise ValueError(f"invalid owner for {role} node {node.name!r}")
            owners[node.name] = layer
        roles[role] = owners
    return roles


def unique_node_names(model) -> list[str]:
    """Give every canonical-source node a deterministic unique name.

    The two role exports are joined verbatim, so graph-local names shared by
    both roles would appear twice.  The deployed assembler publishes that graph
    to ONNX Runtime, which rejects a model with duplicate node names, while the
    canonical graph identity deliberately ignores names.  Unique names therefore
    change only the source bytes: operator, attributes, inputs, outputs and both
    canonical digests stay identical.
    """
    used: set[str] = set()
    renamed = []
    for index, node in enumerate(model.graph.node):
        name = node.name
        if name and name not in used:
            used.add(name)
            continue
        candidate = "%s#%d" % (name or "node", index)
        while candidate in used:
            candidate += "_"
        node.name = candidate
        used.add(candidate)
        renamed.append(candidate)
    return renamed


def _shared_initializer_renames(role0, role1) -> list[str]:
    """Collapse byte-identical shared tables; keep distinct tables apart.

    Both role exports embed the frozen Engram tables under the same names.  The
    canonical source graph keeps exactly one copy when the bytes agree and
    suffixes the second copy when they do not, so no weight is duplicated and
    no differing table is silently merged.
    """
    first = {tensor.name: tensor for tensor in role0.graph.initializer}
    collapsed = []
    for tensor in role1.graph.initializer:
        first_copy = first.get(tensor.name)
        if first_copy is None:
            continue
        same = (first_copy.SerializeToString(deterministic=True) ==
                tensor.SerializeToString(deterministic=True))
        if same:
            continue
        renamed = tensor.name + "/role1"
        for node in role1.graph.node:
            for index, name in enumerate(node.input):
                if name == tensor.name:
                    node.input[index] = renamed
        tensor.name = renamed
        collapsed.append(renamed)
    return collapsed


def declare_cross_group_handoffs(model, owners: dict[int, int]) -> None:
    """Seal live (pre-commit) tensors at the cut using the frozen output types."""
    graph = model.graph
    outputs = {port.name: port for port in graph.output}
    aliases = {node.output[0]: node.input[0] for node in graph.node
               if node.op_type == "Identity" and len(node.input) == len(node.output) == 1
               and node.output[0] in outputs}
    live_outputs = {
        "h": "role0.diag.L1.h_out",
        "pre_mix": "role0.diag.L1.pre_mix_out",
        "compress_len": "role0.layer1.compress_len.next",
        "compress_kv": "role0.layer1.compress_kv.next",
        "index_k": "role0.layer1.index_k.next",
        "compress_idx": "role0.diag.L1.compress_idx",
    }
    for name, output in live_outputs.items():
        live_name = "role1.epoch_input.L1." + name
        rename_tensor(model, aliases[output], live_name)
        graph.value_info.add().CopyFrom(outputs[output])
        graph.value_info[-1].name = live_name

    engram_handoff = "role1.epoch_input.engram_tail"
    rename_tensor(model, ENGRAM_EPOCH, engram_handoff)
    engram_port = next(port for port in graph.input if port.name == SHARED_ENGRAM_TAIL)
    graph.value_info.add().CopyFrom(engram_port)
    graph.value_info[-1].name = engram_handoff

    # Later layers of the original first export read its start position. Route
    # that value from the state's owner, separately from the new cursor value.
    cursor = "role0.layer0.window_cursor"
    cursor_handoff = "role1.epoch_input.window_cursor"
    cursor_port = next(port for port in graph.input if port.name == cursor)
    downstream_reads = 0
    for ordinal, node in enumerate(graph.node):
        if owners[ordinal] < CROSS_GROUP_CUT:
            continue
        for index, name in enumerate(node.input):
            if name == cursor:
                node.input[index] = cursor_handoff
                downstream_reads += 1
    if downstream_reads == 0:
        raise ValueError("cross-group consumer no longer reads the epoch start cursor")
    graph.node.insert(0, onnx.helper.make_node(
        "Identity", [cursor], [cursor_handoff], name="canonical_window_cursor_epoch"))
    for ordinal in reversed(range(len(owners))):
        owners[ordinal + 1] = owners[ordinal]
    owners[0] = 0
    graph.value_info.add().CopyFrom(cursor_port)
    graph.value_info[-1].name = cursor_handoff


def bind_parallel_phases(graph, stages: dict, reference: dict) -> list[dict]:
    """Bind build-time branch labels to the merged source's actual SSA frontier."""
    producers = {name: ordinal for ordinal, node in enumerate(graph.node)
                 for name in node.output if name}
    consumers: dict[str, set] = {}
    for ordinal, node in enumerate(graph.node):
        for name in node.input:
            consumers.setdefault(name, set()).add(ordinal)
    terminals = {value.name for value in graph.output}
    typed = {value.name for value in (*graph.input, *graph.output, *graph.value_info)}
    initializers = {value.name for value in graph.initializer}
    phases = []
    assigned = set()
    for role, ordinals in stages.items():
        for phase in reference["artifacts"][role]["parallel_phases"]:
            join = ordinals[phase["sum_node"]]
            add = graph.node[join]
            if join in assigned or add.op_type != "Add" or len(add.input) != 2:
                raise ValueError("parallel phase has an invalid Add")
            assigned.add(join)
            branches = []
            for rank, branch in enumerate(phase["ranks"]):
                nodes = [ordinals[name] for name in branch["nodes"]]
                owned = set(nodes)
                partial = add.input[rank]
                if (branch["rank"] != rank or not owned or assigned & owned
                        or producers[partial] not in owned or max(nodes) >= join):
                    raise ValueError("parallel phase has invalid rank ownership")
                assigned.update(owned)
                inputs = {name for ordinal in owned for name in graph.node[ordinal].input
                          if name and name not in initializers
                          and producers.get(name) not in owned}
                outputs = {name for ordinal in owned for name in graph.node[ordinal].output
                           if name and (name in terminals or consumers.get(name, set()) - owned)}
                if (inputs | outputs) - typed:
                    raise ValueError(f"untyped {phase['phase']} rank frontier: "
                                     f"{(inputs | outputs) - typed}")
                branches.append({"rank": rank, "node_indices": nodes, "partial": partial,
                                 "inputs": sorted(inputs), "outputs": sorted(outputs)})
            if len(branches) != 2 or len(add.output) != 1 or add.output[0] not in typed:
                raise ValueError("parallel phase has an invalid reduction boundary")
            phases.append({"layer": phase["layer"], "phase": phase["phase"], "ranks": branches,
                           "sum_node_index": join, "output": add.output[0]})
    return phases


def build_canonical_source(generated: Path, reference: dict, *, cut: int = PIPELINE_CUT) -> dict:
    """One original graph shared by the FULL and pipeline layouts.

    The T01 fixture exports three artifacts: the whole model and two role-local
    exports of ``[0,4)`` / ``[4,8)``.  The canonical source is the role split
    joined into one graph:

      * the shared request token input and the stage handoff keep one name per
        tensor (``input_ids`` / ``role1.epoch_input.*``);
      * the two role-local Engram tails become one shared tail state owned by
        the lowest Engram layer (layer 1, role 0); the second Engram layer gets
        an explicit epoch projection of that tail as its cross-role input, so a
        pipeline role never reads another role's persistent state;
      * byte-identical shared initializers collapse to one copy; differing
        graph-local constants keep role-suffixed names;
      * dead graph-local tensors are pruned.

    No weight is copied and no arithmetic changes: every node of either export
    is preserved verbatim (modulo the documented tensor renames), so the same
    source graph enumerates exactly the whole-model computation for the FULL
    layout and the two stage regions for the pipeline layout.
    """
    if cut not in (PIPELINE_CUT, CROSS_GROUP_CUT):
        raise ValueError(f"no toy fixture for cut {cut}")
    role0 = onnx.load(str(generated / reference["artifacts"]["role0"]["file"]))
    role1 = onnx.load(str(generated / reference["artifacts"]["role1"]["file"]))
    parallel = reference.get("parallel_layout")
    recorded = (recorded_role_owners(generated, reference)
                if cut != PIPELINE_CUT or parallel else None)
    rename_tensor(role0, "role0.input_ids", TOKEN_INPUT)
    rename_tensor(role1, "role1.input_ids", TOKEN_INPUT)
    # The stage handoff is one tensor: role0's epoch outputs are role1's inputs.
    rename_tensor(role0, "role0.epoch_output.h", EPOCH_H)
    rename_tensor(role0, "role0.epoch_output.pre_mix", EPOCH_PRE_MIX)
    rename_tensor(role1, "role1.logits", "logits")

    # The two exports reuse graph-local private tensor names; keep one producer
    # per tensor by suffixing the second role's colliding names.
    role0_names = {value.name for value in role0.graph.input}
    role0_names.update(value.name for value in role0.graph.output)
    for node in role0.graph.node:
        role0_names.update(output for output in node.output if output)
    role0_names.update(tensor.name for tensor in role0.graph.initializer)
    private_renames = {}
    for node in role1.graph.node:
        for output in node.output:
            if output and output in role0_names:
                private_renames.setdefault(output, "r1/" + output)
    for node in role1.graph.node:
        for index, name in enumerate(node.input):
            node.input[index] = private_renames.get(name, name)
        for index, name in enumerate(node.output):
            node.output[index] = private_renames.get(name, name)
    for value in (*role1.graph.output, *role1.graph.value_info):
        value.name = private_renames.get(value.name, value.name)

    role1_initializer_renames = _shared_initializer_renames(role0, role1)

    # Role0 ownership is taken before the graph is edited, so the two epoch
    # handoff outputs still resolve to layer 3 (role0's last layer).
    if recorded is None:
        ownership0 = role_ownership(role0, 0, PIPELINE_CUT, ENGRAM_LAYERS[0])

    # One shared Engram tail: role1's hash section consumes an explicit epoch
    # projection of role0's tail state instead of its own persistent tail.
    if SHARED_ENGRAM_TAIL not in {value.name for value in role0.graph.input}:
        raise ValueError("role0 export does not declare the shared Engram tail")
    for node in role1.graph.node:
        for index, name in enumerate(node.input):
            if name == "role1.engram_tail":
                node.input[index] = ENGRAM_EPOCH
    role1.graph.input.remove(next(value for value in role1.graph.input
                                  if value.name == "role1.engram_tail"))
    role1.graph.output.remove(next(value for value in role1.graph.output
                                   if value.name == "role1.engram_tail.next"))
    role1.graph.node.remove(next(node for node in role1.graph.node
                                 if "role1.engram_tail.next" in node.output))
    pruned_role1 = prune_dead_nodes(role1)
    if recorded is None:
        ownership1 = role_ownership(role1, PIPELINE_CUT, LAYER_COUNT,
                                    ENGRAM_LAYERS[-1])
        recorded = {
            "role0": {role0.graph.node[ordinal].name: layer
                      for layer, ordinals in enumerate(ownership0) for ordinal in ordinals},
            "role1": {role1.graph.node[ordinal].name: layer
                      for layer, ordinals in enumerate(ownership1, PIPELINE_CUT)
                      for ordinal in ordinals},
        }

    model = onnx.ModelProto()
    model.ir_version = role0.ir_version
    for opset in role0.opset_import:
        model.opset_import.add().CopyFrom(opset)
    graph = model.graph
    graph.name = "spec272-deepseek-toy-canonical-source"
    epoch = graph.node.add()
    epoch.name = "canonical_engram_tail_epoch"
    epoch.op_type = "Identity"
    epoch.input.append(SHARED_ENGRAM_TAIL)
    epoch.output.append(ENGRAM_EPOCH)
    layer_by_ordinal = {0: 0}
    stage_ordinals: dict[str, dict] = {}
    for role, source in (("role0", role0), ("role1", role1)):
        stage_ordinals[role] = {}
        for node in source.graph.node:
            layer_by_ordinal[len(graph.node)] = recorded[role][node.name]
            if parallel:
                stage_ordinals[role][node.name] = len(graph.node)
            graph.node.add().CopyFrom(node)
        graph.value_info.extend(source.graph.value_info)

    produced = set()
    for node in graph.node:
        produced.update(output for output in node.output if output)
    input_names = set()
    for source in (role0, role1):
        for value in source.graph.input:
            if value.name in input_names or value.name in produced:
                continue
            input_names.add(value.name)
            graph.input.add().CopyFrom(value)
    output_names = set()
    for source in (role0, role1):
        for value in source.graph.output:
            if value.name in output_names:
                continue
            output_names.add(value.name)
            graph.output.add().CopyFrom(value)
    for name in output_names:
        if name not in produced:
            raise ValueError("canonical graph output '" + name + "' has no producer")
    initializer_bytes: dict[str, bytes] = {}
    for source in (role0, role1):
        for tensor in source.graph.initializer:
            wire = tensor.SerializeToString(deterministic=True)
            known = initializer_bytes.get(tensor.name)
            if known is not None:
                if known != wire:
                    raise ValueError("role exports disagree on initializer '" +
                                     tensor.name + "'")
                continue
            initializer_bytes[tensor.name] = wire
            graph.initializer.add().CopyFrom(tensor)
    if cut == CROSS_GROUP_CUT:
        declare_cross_group_handoffs(model, layer_by_ordinal)
    dropped = drop_unconsumed_inputs(model)
    renamed_nodes = unique_node_names(model)
    if len(layer_by_ordinal) != len(graph.node):
        raise ValueError("canonical ownership covers %d of %d nodes" %
                         (len(layer_by_ordinal), len(graph.node)))
    if sorted(layer_by_ordinal) != list(range(len(graph.node))):
        raise ValueError("canonical ownership is not a dense node cover")

    # Cross-role frontier of the pipeline cut: every tensor one role produces
    # and the other consumes, in deterministic order.
    producers: dict[str, int] = {}
    for index, node in enumerate(graph.node):
        for output in node.output:
            if output:
                producers.setdefault(output, index)
    crossing = set()
    for index, node in enumerate(graph.node):
        consumer_role = "role0" if layer_by_ordinal[index] < cut else "role1"
        for name in node.input:
            producer = producers.get(name)
            if producer is None:
                continue
            producer_role = "role0" if layer_by_ordinal[producer] < cut else "role1"
            if producer_role == consumer_role:
                continue
            if producer_role != "role0" or consumer_role != "role1":
                raise ValueError("canonical tensor '" + name +
                                 "' crosses the pipeline roles backwards")
            crossing.add(name)
    if cut == CROSS_GROUP_CUT:
        typed = {value.name for value in graph.value_info}
        if crossing != typed:
            raise ValueError(f"cross-group frontier differs from its typed ports: {crossing ^ typed}")
        onnx.checker.check_model(model)

    ordinals_by_layer = [[] for _ in range(LAYER_COUNT)]
    for ordinal in sorted(layer_by_ordinal):
        ordinals_by_layer[layer_by_ordinal[ordinal]].append(ordinal)
    node_ids = node_ids_by_layer(ordinals_by_layer)
    result = {
        "model": model,
        "layer_by_ordinal": layer_by_ordinal,
        "ordinals_by_layer": ordinals_by_layer,
        "nodes": node_ids,
        "boundary_outputs": sorted(crossing),
        "dropped_input_declarations": dropped,
        "renamed_duplicate_nodes": renamed_nodes,
        "pruned_role1_nodes": pruned_role1,
        "role1_initializer_renames": role1_initializer_renames,
        "private_tensor_renames": sorted(private_renames),
        "node_count": len(graph.node),
        "node_count_per_layer": [len(values) for values in ordinals_by_layer],
    }
    if parallel:
        result["parallel_phases"] = bind_parallel_phases(graph, stage_ordinals, reference)
        onnx.checker.check_model(model)
    return result


def save_external(model, path: Path, data_name: str) -> None:
    """Save the graph with its non-empty initializers as one external object.

    The maintained native ONNX reader authenticates each external range by its
    exact byte length and rejects the ONNX "length=0 means rest-of-file"
    convention for an explicitly empty tensor, so zero-element initializers
    stay inline (they carry no bytes and the inline export already contains
    them).  Every other initializer moves to the single data object with its
    normalized little-endian bytes, which keeps the canonical initializer
    identity identical to the inline export.
    """
    blobs = []
    offset = 0
    typed_fields = ("float_data", "int32_data", "int64_data", "double_data",
                    "uint64_data", "string_data")
    for initializer in model.graph.initializer:
        count = _element_count(initializer.dims)
        if count == 0:
            continue
        array = np.asarray(numpy_helper.to_array(initializer))
        if array.dtype.byteorder == ">" or (
                array.dtype.byteorder == "=" and not np.little_endian):
            array = array.byteswap().view(array.dtype.newbyteorder("<"))
        content = np.ascontiguousarray(array).tobytes(order="C")
        initializer.ClearField("raw_data")
        for field in typed_fields:
            initializer.ClearField(field)
        del initializer.external_data[:]
        for key, value in (("location", data_name), ("offset", str(offset)),
                           ("length", str(len(content)))):
            entry = initializer.external_data.add()
            entry.key = key
            entry.value = value
        initializer.data_location = TensorProto.EXTERNAL
        blobs.append(content)
        offset += len(content)
    (path.parent / data_name).write_bytes(b"".join(blobs))
    path.write_bytes(model.SerializeToString())


def layer_schedule(facts: dict):
    schedule = []
    previous_full = {}
    for row in facts["layer_schedule"]:
        kind = row["kind"]
        if kind == "SWA":
            attention, compression = "SWA", "none"
        elif kind.startswith("Full"):
            attention = "FULL"
            compression = "ratio%d" % row["compress_ratio"]
        elif kind.startswith("Reuse"):
            attention = "REUSE"
            compression = "ratio%d" % row["compress_ratio"]
        elif kind.startswith("Reindex"):
            attention = "REINDEX"
            compression = "ratio%d" % row["compress_ratio"]
        else:
            raise ValueError("unknown layer kind " + kind)
        layer = row["layer"]
        if attention == "FULL":
            previous_full[compression] = layer
        entry = {
            "index": layer,
            "attention": attention,
            "compression": compression,
            "engram": bool(row["engram"]),
            "kvProducer": None,
            "indexKProducer": None,
            "candidateMaskProducer": None,
            "indexSource": bool(row["index_source"]),
            "candidateSource": bool(row["candidate_source"]),
            "candidateConsumer": bool(row["candidate_consumer"]),
        }
        if attention != "SWA":
            owner = previous_full[compression]
            entry["kvProducer"] = owner
            entry["indexKProducer"] = owner
        if attention == "FULL" and row["candidate_source"]:
            entry["candidateMaskProducer"] = layer
        elif row["candidate_consumer"]:
            entry["candidateMaskProducer"] = previous_full["ratio1"]
        schedule.append(entry)
    return schedule


def valid_region(suffix: str, shape: list, layer: int) -> dict:
    if suffix == "window_kv":
        return {"kind": "window", "capacity": shape[1] if len(shape) > 1 else 1,
                "ratio": 0}
    if suffix in ("window_cursor", "compress_len"):
        return {"kind": "count", "capacity": 1, "ratio": 0}
    if suffix == "engram_tail":
        return {"kind": "prefix-tail", "capacity": ENGRAM_TAIL_CAPACITY,
                "ratio": 0}
    return {"kind": "compressed-group", "capacity": 0,
            "ratio": 2 if layer < PIPELINE_CUT else 1}


#: Canonical slot order and inclusion rules: the role exports declare a window
#: cursor per layer but only the first layer of each role interval consumes it,
#: the compression owner layers own the compressed buffers, and the two Engram
#: layers share one tail state in the canonical source graph.
CANONICAL_SLOT_ORDER = ("window_kv", "window_cursor", "compress_kv", "index_k",
                        "compress_len", "kv_state", "score_state",
                        "engram_tail")


def canonical_facts(reference: dict, schedule: list, nodes: list) -> dict:
    """Versioned ``deepseek_v41`` facts of the one canonical source model.

    Both layouts share this facts section: the semantic layers, node ownership,
    state slots and generation contract are properties of the model, not of the
    layout.  Only the physical state bindings differ per layout.
    """
    artifacts = reference["artifacts"]
    template = {}
    for artifact in ("role0", "role1"):
        for slot in artifacts[artifact]["state_slots"]:
            name = slot["name"].split(".", 1)[1]
            if name.startswith("layer"):
                template.setdefault((artifact, name), slot)
            elif name == "engram_tail":
                template.setdefault((artifact, "engram_tail"), slot)
    layers = []
    for entry in schedule:
        index = entry["index"]
        artifact = "role0" if index < PIPELINE_CUT else "role1"
        prefix = "layer%d." % index
        available = {}
        for (source_artifact, name), slot in template.items():
            if source_artifact != artifact:
                continue
            if name.startswith(prefix):
                available[name[len(prefix):]] = slot
            elif name == "engram_tail" and index == ENGRAM_LAYERS[0]:
                available["engram_tail"] = slot
        slots = []
        ratio = 2 if index < PIPELINE_CUT else 1
        keep_cursor = index in (0, PIPELINE_CUT)
        for suffix in CANONICAL_SLOT_ORDER:
            if suffix == "window_kv":
                include = True
            elif suffix == "window_cursor":
                include = keep_cursor
            elif suffix in ("compress_kv", "index_k", "compress_len"):
                # Only the FULL owner of a compression group owns the
                # compressed buffers and its length; the role export declares
                # no per-layer copy on the Reuse/Reindex layers.
                include = entry["compression"] != "none" and entry["kvProducer"] == index
            elif suffix in ("kv_state", "score_state"):
                include = (entry["compression"] != "none" and ratio > 1 and
                           entry["kvProducer"] == index)
            else:
                include = (entry["engram"] and
                           index == ENGRAM_LAYERS[0])
            if not include:
                continue
            slot = available.get(suffix)
            if slot is None:
                raise ValueError("role export has no state template for layer%d.%s" %
                                 (index, suffix))
            slot_entry = {
                "name": "layer%d.%s" % (index, suffix),
                "dtype": slot["dtype"],
                "shape": slot["shape"],
                "validRegion": valid_region(suffix, slot["shape"], index),
            }
            init = slot.get("init")
            if init is not None and init.get("kind", "zeros") != "zeros":
                slot_entry["init"] = dict(init)
            slots.append(slot_entry)
        if not slots:
            raise ValueError("layer %d has no state slot" % index)
        layers.append({
            "index": index,
            "attention": entry["attention"],
            "compression": entry["compression"],
            "engram": entry["engram"],
            "nodes": nodes[index],
            "kvProducer": entry["kvProducer"],
            "indexKProducer": entry["indexKProducer"],
            "candidateMaskProducer": entry["candidateMaskProducer"],
            "indexSource": entry["indexSource"],
            "candidateSource": entry["candidateSource"],
            "candidateConsumer": entry["candidateConsumer"],
            "stateSlots": slots,
        })
    return {
        "schema": "ndnsf-di-deepseek-v41-facts-v1",
        "adapterId": "deepseek-v41",
        "modelName": MODEL_NAME,
        "revision": REVISION,
        "layerCount": LAYER_COUNT,
        "hiddenSize": HIDDEN_SIZE,
        "engram": {"layers": list(ENGRAM_LAYERS), "layout": ENGRAM_LAYOUT},
        "generation": {
            "tokenInputName": TOKEN_INPUT,
            "vocabularySize": VOCABULARY_SIZE,
            "eosTokenIds": list(EOS_TOKEN_IDS),
            "positionInputPolicy": "",
            "maxContextTokens": MAX_CONTEXT_TOKENS,
        },
        "nonModelInputMaxBytes": 16 << 20,
        "nonModelInputMaxTensors": 512,
        "layers": layers,
        "legalWholeLayerCuts": list(LEGAL_WHOLE_LAYER_CUTS),
    }


def canonical_state_slots(facts: dict):
    """(layer, semantic slot) pairs in model order."""
    for layer in facts["layers"]:
        for slot in layer["stateSlots"]:
            yield layer["index"], slot


def add_cross_group_facts(facts: dict, canonical: dict, config: dict) -> None:
    facts["schema"] = "ndnsf-di-deepseek-v41-facts-v2"
    facts["legalWholeLayerCuts"] = [CROSS_GROUP_CUT]
    facts["parallel"] = {
        "shardableAxes": [
            {"name": kind, "kind": kind, "extent": config[field], "blockMultiple": 1,
             "replicable": False, "stateOwner": True}
            for kind, field in (("query_heads", "n_heads"), ("output_groups", "o_groups"),
                                ("index_heads", "index_n_heads"))
        ],
        "expertParallel": {"count": config["n_routed_experts"],
                           "topK": config["n_activated_experts"], "shardMultiple": 1},
        "blockMultiple": 1, "legalDegrees": [1], "engramMode": "host-gather",
    }
    model = canonical["model"]
    owners = canonical["layer_by_ordinal"]
    types = {value.name: value.type.tensor_type for value in model.graph.value_info}
    kinds = (("compress_kv", "compress_kv"), ("index_k", "index_k"),
             ("topk_idx", "compress_idx"), ("counters", "compress_len"))
    entries = []
    for kind, port in kinds:
        name = "role1.epoch_input.L1." + port
        producer, = {owners[i] for i, node in enumerate(model.graph.node) if name in node.output}
        consumers = sorted({owners[i] for i, node in enumerate(model.graph.node)
                            if name in node.input and owners[i] != producer})
        tensor = types[name]
        entries.append({
            "producerLayer": producer, "tensorKind": kind, "consumers": consumers,
            "liveTensor": name,
            "dtype": {TensorProto.INT64: "int64", TensorProto.FLOAT: "float32"}[tensor.elem_type],
            "shape": [dim.dim_value if dim.HasField("dim_value") else dim.dim_param
                      for dim in tensor.shape.dim],
            "validRegion": {"kind": "count", "capacity": 1, "ratio": 0} if kind == "counters"
                           else valid_region(port, [], producer),
            "counters": [f"layer{producer}.compress_len"],
        })
    facts["carriedState"] = entries


def physical_state_name(semantic: str) -> tuple[str, str]:
    if semantic.endswith(".engram_tail"):
        return SHARED_ENGRAM_TAIL, SHARED_ENGRAM_TAIL_NEXT
    layer = int(semantic[len("layer"):semantic.index(".")])
    owner = "role0" if layer < PIPELINE_CUT else "role1"
    name = owner + "." + semantic
    return name, name + ".next"


def node_mapping(ordinals_by_layer: list) -> dict:
    mapping = {}
    for layer, ordinals in enumerate(ordinals_by_layer):
        for position, ordinal in enumerate(sorted(ordinals)):
            node_id = ("layer-%d" % layer if position == 0 else
                       "layer-%d/onnx/%d" % (layer, ordinal))
            mapping[node_id] = [ordinal]
    return mapping


def node_ids_by_layer(ordinals_by_layer: list) -> list:
    mapping = node_mapping(ordinals_by_layer)
    nodes = [[] for _ in ordinals_by_layer]
    for node_id, ordinals in mapping.items():
        layer = int(node_id.split("/")[0].split("-")[1])
        nodes[layer].append(node_id)
    return nodes


def state_table(layout: str, facts: dict, cut: int = PIPELINE_CUT):
    """semantic facts slot -> physical input/output tensors of one layout."""
    if layout == "full":
        role_of_layer = lambda layer: FULL_ROLE
        roles = [FULL_ROLE]
    else:
        role_of_layer = lambda layer: ROLE0 if layer < cut else ROLE1
        roles = [ROLE0, ROLE1]
    state_inputs = {role: {} for role in roles}
    state_outputs = {role: {} for role in roles}
    ordered = []
    for layer, slot in canonical_state_slots(facts):
        role = role_of_layer(layer)
        physical_input, physical_output = physical_state_name(slot["name"])
        state_inputs[role][slot["name"]] = [physical_input]
        state_outputs[role][slot["name"]] = [physical_output]
        ordered.append((role, slot["name"], physical_input, physical_output,
                        slot["dtype"], slot["shape"]))
    return state_inputs, state_outputs, ordered


def generation_options(facts: dict, ordered_states: list) -> dict:
    inputs = [item[2] for item in ordered_states]
    outputs = [item[3] for item in ordered_states]
    successors = ",".join("%s=%s" % (left, right)
                          for left, right in zip(inputs, outputs))
    return {
        "tokenInputName": facts["generation"]["tokenInputName"],
        "eosTokenIds": list(EOS_TOKEN_IDS),
        "maxNewTokens": MAX_NEW_TOKENS["main"],
        "outputMode": "TOKEN_STREAMING",
        "useCache": True,
        "sampling": {
            "mode": "Greedy",
            "temperature": 0.0,
            "topK": 1,
            "topP": 1.0,
            "repetitionPenalty": 1.0,
            "seed": SEED,
        },
        "stateInputNames": inputs,
        "stateOutputNames": outputs,
        "stateSuccessorMap": successors,
        "stopStrings": [],
    }


def model_descriptor(layout: str, source_identity: dict) -> dict:
    adapter = dict(ADAPTER)
    for field, domain in ADAPTER_SCHEMA_DOMAINS.items():
        adapter[field] = digest_text(domain)
    content = canonical_digest({
        "layout": layout,
        "source_digest": source_identity["source_digest"],
        "graph_digest": source_identity["graph_digest"],
        "initializer_digest": source_identity["initializer_digest"],
    })
    semantics = canonical_digest({
        "layout": layout,
        "model": MODEL_NAME,
        "revision": REVISION,
        "toy_version": TOY_VERSION,
        "layer_count": LAYER_COUNT,
        "facts": "deepseek-v41-catalog-facts",
    })
    return {
        "model_name": MODEL_NAME,
        "content_digest": content,
        "semantics_digest": semantics,
        "graph_digest": source_identity["graph_digest"],
        "model_format": "onnx",
        "precision": "fp32",
        "adapter": adapter,
        "source_revision": REVISION,
    }


def role_receipt(layout: str, role: str, layer_begin: int, layer_end: int,
                 source_identity: dict, model_manifest_digest: str,
                 state_inputs: dict, state_outputs: dict,
                 boundary_outputs: list, ordinals: list) -> str:
    """Prepared receipt of one role of one layout over the shared source.

    The receipt binds the layout's role to the one canonical graph/initializer
    identity and the exact node, state and boundary selection it prepares; the
    FULL and pipeline layouts therefore seal distinct receipts over the same
    original model.
    """
    return canonical_digest({
        "schema": "spec272/deepseek-v41-toy.layout-role-receipt/1",
        "layout": layout,
        "role": role,
        "layers": [layer_begin, layer_end],
        "source_digest": source_identity["source_digest"],
        "graph_digest": source_identity["graph_digest"],
        "initializer_digest": source_identity["initializer_digest"],
        "model_manifest_digest": model_manifest_digest,
        "node_ordinals": sorted(ordinals),
        "state_inputs": sorted([name, physical[0]]
                               for name, physical in state_inputs.items()),
        "state_outputs": sorted([name, physical[0]]
                                for name, physical in state_outputs.items()),
        "boundary_outputs": list(boundary_outputs),
    })


def build_catalog(layout: str, descriptor: dict, source_row: dict,
                  source_identity: dict, facts: dict, mapping: dict,
                  state_inputs: dict, state_outputs: dict,
                  boundary_outputs: list, model_manifest_digest: str,
                  cut: int = PIPELINE_CUT) -> dict:
    full = layout == "full"
    roles = [FULL_ROLE] if full else [ROLE0, ROLE1]
    splitter = {
        "kind": "DEEPSEEK_V41",
        "roles": roles,
        "input_ingress_role": roles[0],
        "result_egress_role": roles[-1],
        "boundary_outputs": list(boundary_outputs),
        "facts_digest": canonical_digest(facts),
        "artifact_digests_by_role": {
            role: [source_row["role_receipts"][role]] for role in roles},
        "fragment_digests_by_role": {
            role: canonical_digest({
                "layout": layout,
                "role": role,
                "graph_digest": descriptor["graph_digest"],
                "initializer_digest": source_identity["initializer_digest"],
                "state_inputs": sorted(state_inputs[role].items()),
                "state_outputs": sorted(state_outputs[role].items()),
                "layers": [0, LAYER_COUNT] if full else
                          ([0, cut] if role == ROLE0 else [cut, LAYER_COUNT]),
            }) for role in roles},
        "resources_by_role": {role: dict(RESOURCE_PROFILE) for role in roles},
    }
    if not full:
        splitter["layer_cut"] = cut
    source_root = "/ndnsf/spec272/deepseek-v41-toy"
    if cut == CROSS_GROUP_CUT:
        source_root += "/cross-group"
    catalog = {
        "schema": "ndnsf-di-native-request-catalog-v1",
        "model": descriptor,
        "source": {
            "data_name": source_root + "/source",
            "file": source_row["file"],
            "bytes": source_row["bytes"],
            "digest": source_row["digest"],
            "canonical_graph_digest": descriptor["graph_digest"],
            "model_manifest_digest": model_manifest_digest,
            # The catalog source keeps its initializers inline (see the module
            # docstring): the native reader derives the canonical initializer
            # content identity from the graph bytes, so a second pinned
            # initializer object is never needed or accepted.
        },
        "recipe": {
            "artifact_profile_digest": canonical_digest({
                "kind": "artifact-profile",
                "layout": layout,
                "adapter": "deepseek-v41",
                "precision": "fp32",
                "quantization": "none",
            }),
            "assembler_descriptor_digest": canonical_digest({
                "kind": "assembler-descriptor",
                "layout": layout,
                "assembler": "native-onnx-whole-region-v1",
            }),
            "backend_abi": "onnxruntime-1-cpu",
            "precision": "fp32",
            "quantization": "none",
            "layout": "native",
            "padding": "none",
            "protection_epoch": "epoch-1",
            "max_source_bytes": RECIPE_MAX_SOURCE_BYTES,
            "max_assembled_bytes": RECIPE_MAX_ASSEMBLED_BYTES,
            "max_nodes": RECIPE_MAX_NODES,
        },
        "publication": {
            "artifact_root": source_root + "/artifacts",
            "package_manifest_digest": model_manifest_digest,
            "material_bundle_policy": "prepared-role-v1",
            "max_publication_bytes": PUBLICATION_MAX_BYTES,
        },
        "input_format": "OPAQUE",
        "max_payload_bytes": MAX_PAYLOAD_BYTES,
        "splitter": splitter,
        "deepseek_v41": facts,
        "node_mapping": mapping,
        "state_inputs": state_inputs,
        "state_outputs": state_outputs,
    }
    return catalog


def asset_recipe(source_row: dict, tokenizer_row: dict) -> dict:
    return {
        "assetId": MODEL_NAME,
        "recipeVersion": 2,
        "repository": "spec272/local-toy",
        "revision": REVISION,
        "license": {
            "identifier": "test-only",
            "repository": "spec272/local-toy",
            "revision": REVISION,
            "fileRole": "tokenizer",
        },
        "toolVersions": {
            "python": "3.8+",
            "onnx": "1.17.0",
            "onnxruntime": "1.23.2",
            "numpy": "1.26.4",
        },
        "transforms": [
            {"tool": "tests/fixtures/spec272/export_catalog.py",
             "step": "generated/" + source_row["file"],
             "sha256": file_sha256(HERE / "export_catalog.py")},
            {"tool": "export_catalog.py", "step": "inline-catalog-source",
             "normalized_initializer_asset": source_row["initializer_file"],
             "note": "one canonical source graph and one initializer set serve "
                     "both the FULL and pipeline layouts; the catalog source "
                     "keeps every initializer inline so the provider's "
                     "assembled role model is self-contained; the normalized "
                     "initializer artifact is committed for the sealed asset "
                     "package identity and is not pinned by the catalog "
                     "source"},
        ],
        "modelContract": {
            "layers": LAYER_COUNT,
            "hiddenSize": HIDDEN_SIZE,
            "vocabularySize": VOCABULARY_SIZE,
            "eosTokenIds": list(EOS_TOKEN_IDS),
            "maxContextTokens": MAX_CONTEXT_TOKENS,
            "inputIds": TOKEN_INPUT,
            "outputs": "logits",
            "stateSlots": "deepseek_v41.layers[*].stateSlots",
            "nodeMapping": "deepseek_v41.layers[*].nodes",
        },
        "files": {
            "canonicalGraph": {
                "path": source_row["file"],
                "bytes": source_row["bytes"],
                "sha256": source_row["digest"][len("sha256:"):],
            },
            "canonicalWeights": {
                "path": source_row["initializer_file"],
                "bytes": source_row["initializer_bytes"],
                "sha256": source_row["initializer_digest"][len("sha256:"):],
            },
            "tokenizer": tokenizer_row,
        },
    }


def sealed_manifest(recipe: dict) -> dict:
    return {
        "schema": "ndnsf-model-assets-v1",
        "state": "SEALED",
        "assetId": recipe["assetId"],
        "recipeVersion": recipe["recipeVersion"],
        "recipeDigest": sha256_hex(canonical_json(recipe).encode("utf-8")),
        "repository": recipe["repository"],
        "revision": recipe["revision"],
        "license": recipe["license"],
        "toolVersions": recipe["toolVersions"],
        "transforms": recipe["transforms"],
        "modelContract": recipe["modelContract"],
        "files": recipe["files"],
    }


def rank_reference_artifacts(layout: str, schedule: list, phases: list) -> dict:
    """Bind independent reference keys to the physical ports observed on each rank."""
    cuts = (0, PIPELINE_CUT, len(schedule)) if layout == "tp-ep" else (0, len(schedule))
    artifacts = {}
    for stage, (begin, end) in enumerate(zip(cuts, cuts[1:])):
        for rank in range(2):
            outputs = {}
            for phase in phases:
                layer, name = phase["layer"], phase["phase"]
                if not begin <= layer < end:
                    continue
                prefix = f"layer{layer}"
                outputs[phase["ranks"][rank]["partial"]] = f"{prefix}.rank.{name}.{rank}"
                if rank == 0:
                    outputs[phase["output"]] = f"{prefix}.rank.{name}.sum"
                    if name == "routed-experts":
                        region = 0 if layer < PIPELINE_CUT else 1
                        for kind in ("moe_experts", "moe_weights"):
                            outputs[f"role{region}.diag.L{layer}.{kind}"] = f"{prefix}.{kind}"
            if rank == 0 and layout != "ep":
                for row in schedule[begin:end]:
                    layer = row["index"]
                    region = 0 if layer < PIPELINE_CUT else 1
                    if row["candidateSource"]:
                        outputs[f"role{region}.diag.L{layer}.candidates"] = f"layer{layer}.candidates"
            artifacts[f"rank{stage}-{rank}"] = {
                "file": CANONICAL_SOURCE_FILE, "layers": [begin, end],
                "has_head": False, "has_embed": False, "state_slots": [],
                "rank_outputs": outputs,
            }
    return artifacts


def local_profile(layout: str, recipe_row: dict, catalog_row: dict,
                  options_row: dict, roles: list) -> dict:
    full = layout == "full"
    if full:
        providers = [{"roles": [FULL_ROLE], "node": "local", "gpu_devices": []}]
    else:
        providers = [
            {"roles": [ROLE0], "node": "local", "gpu_devices": []},
            {"roles": [ROLE1], "node": "local", "gpu_devices": []},
        ]
    nodes = [{"id": "local", "host": "local", "cpus": 8, "gpu_devices": []}]
    profile = {
        "schema": "ndnsf-experiment-local-profile-v1",
        "id": "deepseek-v41-toy-local-" + layout,
        "assetRecipe": recipe_row,
        "catalog": catalog_row,
        "generationOptions": options_row,
        "model": {
            "name": MODEL_NAME,
            "family": "deepseek",
            "repository": MODEL_NAME,
            "revision": REVISION,
            "precision": "fp32",
            "quantization": "none",
        },
        "budgets": dict(BUDGETS),
        "canonicalGraphIdentity": None,  # filled by caller
        "requestIdentities": {
            "taskDescriptor": digest_text(
                "spec272/deepseek-v41/task-descriptor/text-generation-v1"),
            "adapterComposition": digest_text(
                "spec272/deepseek-v41/adapter-composition/onnxruntime/fp32/v1"),
            "inputLayout": digest_text(
                "spec272/deepseek-v41/input-layout/tensor-bundle/input_ids/"
                "int64/[1,seq]/v1"),
        },
        "platform": {"kind": "host"},
        "providers": providers,
        "nodes": nodes,
        "plannerKind": "onnx-dag",
        "fixture": {
            "tensor_name": TOKEN_INPUT,
            "turns": [
                {"input_tokens": list(PROMPT_TOKENS),
                 "generation": {"maxNewTokens": MAX_NEW_TOKENS["main"],
                                "generationId": GENERATION_IDS[0]}},
                {"input_tokens": list(SHORT_PROMPT_TOKENS),
                 "generation": {"maxNewTokens": MAX_NEW_TOKENS["short"],
                                "generationId": GENERATION_IDS[1]}},
            ],
            "expected_committed_prefix": [MAX_NEW_TOKENS["main"],
                                          MAX_NEW_TOKENS["short"]],
        },
    }
    if full:
        profile["providerCapture"] = {
            "provider-0": {
                "capture-complete-kv-state": True,
                "capture-logits-output": list(ORACLE_CAPTURE_LOGITS_OUTPUTS),
                "capture-max-request-bytes": ORACLE_CAPTURE_MAX_REQUEST_BYTES,
            },
        }
    else:
        profile["providerCapture"] = {
            "provider-" + str(index): {
                "capture-complete-kv-state": True,
                "capture-logits-output": list(ORACLE_CAPTURE_ROLE_OUTPUTS[role]),
                "capture-max-request-bytes": ORACLE_CAPTURE_MAX_REQUEST_BYTES,
            }
            for index, role in enumerate(roles)
        }
    return profile


#: Point-to-point MiniNDN placement used by the T03 two-Provider run. The
#: topology hosts are fixed so the generated profile cannot silently bind a
#: different graph; the committed topology bytes are copied into `generated/`
#: and digest-bound from the profile.
MININDN_ACTOR_NODES = {"controller": "router", "authority": "router",
                       "repo": "router", "requester": "requester"}


def minindn_local_profile(profile: dict, hosts: list, topology_row: dict) -> dict:
    """Project the frozen profile onto its matching MiniNDN star topology.

    Only the placement fields change: platform, Provider nodes and node table.
    The frozen turns, budgets, request identities and asset commitments stay
    byte-identical to the corresponding host profile.
    """
    provider_nodes = [f"provider{index}" for index in range(len(profile["providers"]))]
    expected = ["requester", *provider_nodes, "router"]
    if sorted(hosts) != sorted(expected):
        raise ValueError("MININDN_TOPOLOGY_HOSTS_MISMATCH")
    variant = json.loads(json.dumps(profile))
    variant["id"] = profile["id"] + "-minindn"
    variant["platform"] = {
        "kind": "minindn",
        "topology": dict(topology_row),
        "default_node": "router",
        "actor_nodes": dict(MININDN_ACTOR_NODES),
    }
    for row, node in zip(variant["providers"], provider_nodes):
        row["node"] = node
        row["gpu_devices"] = []
    variant["nodes"] = [{"id": host, "host": host, "cpus": 8, "gpu_devices": []}
                        for host in expected]
    return variant


# ---------------------------------------------------------------------------
# Main export
# ---------------------------------------------------------------------------

#: Files this exporter owns.  They are rewritten (or removed) on every run so a
#: stale layout input cannot survive a changed export.
EXPORTED_FILES = (
    "catalog-full.json", "catalog-pp.json",
    "local-profile-full.json", "local-profile-pp.json",
    "asset-recipe.json", "asset-manifest.json",
    "generation-options.json", "tokenizer.json", "catalog-files.json",
    CANONICAL_SOURCE_FILE, CANONICAL_EXTERNAL_FILE, CANONICAL_DATA_FILE,
)


def export(fixture_root: Path, reference: dict, topology: Path | None = None,
           *, cut: int = PIPELINE_CUT) -> dict:
    generated = fixture_root
    if cut == CROSS_GROUP_CUT:
        generated = fixture_root / "cross-group"
        generated.mkdir(exist_ok=True)
    schedule = layer_schedule(reference)
    for name in EXPORTED_FILES + (
            "catalog-rank.json", "local-profile-rank.json", "local-profile-rank-minindn.json",
            "asset-recipe-full.json", "asset-recipe-pp.json",
            "asset-manifest-pp.json", "model-manifest-full.json",
            "model-manifest-pp.json", "generation-options-full.json",
            "generation-options-pp.json", "deepseek_v41_toy_full_t03.onnx",
            "deepseek_v41_toy_full_t03_ext.onnx",
            "deepseek_v41_toy_full_t03_ext.data",
            "deepseek_v41_toy_pp_t03.onnx", "deepseek_v41_toy_pp_t03_ext.onnx",
            "deepseek_v41_toy_pp_t03_ext.data", "local-profile-pp-minindn.json"):
        path = generated / name
        if path.is_file() or path.is_symlink():
            path.unlink()

    canonical = build_canonical_source(fixture_root, reference, cut=cut)
    inline_path = generated / CANONICAL_SOURCE_FILE
    external_path = generated / CANONICAL_EXTERNAL_FILE
    write_bytes(inline_path, canonical["model"].SerializeToString())
    inline_identity = canonical_onnx_identity(inline_path)
    save_external(canonical["model"], external_path, CANONICAL_DATA_FILE)
    external_identity = canonical_onnx_identity(external_path)
    if (external_identity["graph_digest"] != inline_identity["graph_digest"] or
            external_identity["initializer_digest"] !=
            inline_identity["initializer_digest"]):
        raise ValueError("external-data asset changed the canonical ONNX identity")
    data_path = generated / CANONICAL_DATA_FILE
    if not data_path.is_file():
        raise ValueError("normalized initializer asset was not written")
    source_file_sha = file_sha256(inline_path)
    source_data_sha = file_sha256(data_path)
    source_identity = {
        "source_digest": "sha256:" + source_file_sha,
        "graph_digest": inline_identity["graph_digest"],
        "initializer_digest": inline_identity["initializer_digest"],
    }
    facts = canonical_facts(reference, schedule, canonical["nodes"])
    if cut == CROSS_GROUP_CUT:
        add_cross_group_facts(facts, canonical, reference["config"])
    mapping = node_mapping(canonical["ordinals_by_layer"])

    tokenizer_path = generated / "tokenizer.json"
    write_json(tokenizer_path, TOKENIZER_OBJECT)
    tokenizer_row = file_row(tokenizer_path, generated)
    recipe = asset_recipe({
        "file": inline_path.name,
        "bytes": inline_path.stat().st_size,
        "digest": "sha256:" + source_file_sha,
        "initializer_file": data_path.name,
        "initializer_bytes": data_path.stat().st_size,
        "initializer_digest": "sha256:" + source_data_sha,
    }, tokenizer_row)
    recipe_path = generated / "asset-recipe.json"
    write_json(recipe_path, recipe)
    recipe_row = file_row(recipe_path, generated)
    manifest = sealed_manifest(recipe)
    manifest_path = generated / "asset-manifest.json"
    write_json(manifest_path, manifest)
    manifest_digest = file_digest(manifest_path)
    source_identity["model_manifest_digest"] = manifest_digest
    model_manifest_digest = manifest_digest

    exports = {}
    endpoints = {"full": ([FULL_ROLE], [0, LAYER_COUNT]),
                 "pp": ([ROLE0, ROLE1], [0, cut, LAYER_COUNT])}
    options = None
    for layout in (("pp",) if cut == CROSS_GROUP_CUT else ("full", "pp")):
        roles, cuts = endpoints[layout]
        state_inputs, state_outputs, ordered_states = state_table(layout, facts, cut)
        role_receipts = {}
        for index, role in enumerate(roles):
            begin, end = cuts[index], cuts[index + 1]
            if layout == "full":
                ordinals = list(range(canonical["node_count"]))
                boundary = []
            else:
                ordinals = [ordinal for ordinal in range(canonical["node_count"])
                            if begin <= canonical["layer_by_ordinal"][ordinal] < end]
                boundary = list(canonical["boundary_outputs"])
            role_receipts[role] = role_receipt(
                layout, role, begin, end, source_identity, model_manifest_digest,
                state_inputs[role], state_outputs[role], boundary, ordinals)
        descriptor = model_descriptor(layout, source_identity)
        catalog = build_catalog(layout, descriptor, {
            "file": inline_path.name,
            "bytes": inline_path.stat().st_size,
            "digest": "sha256:" + source_file_sha,
            "role_receipts": role_receipts,
        }, source_identity, facts, mapping, state_inputs, state_outputs,
            canonical["boundary_outputs"] if layout == "pp" else [],
            model_manifest_digest, cut)
        catalog_path = generated / ("catalog-" + layout + ".json")
        write_json(catalog_path, catalog)
        catalog_row = file_row(catalog_path, generated)
        if options is None:
            options = generation_options(facts, ordered_states)
            write_json(generated / "generation-options.json", options)
            options_row = file_row(generated / "generation-options.json",
                                   generated)
        profile = local_profile(layout, recipe_row, catalog_row, options_row,
                                roles)
        if cut == CROSS_GROUP_CUT:
            profile["id"] += "-cross-group"
            for index, role in enumerate(roles):
                begin, end = cuts[index:index + 2]
                named = [physical_state_name(f"layer{layer}.window_cursor")[1]
                         for layer in range(begin, end)]
                if index == 0:
                    named.extend(canonical["boundary_outputs"])
                else:
                    named.append("logits")
                profile["providerCapture"][f"provider-{index}"]["capture-logits-output"] = named
        profile["canonicalGraphIdentity"] = inline_identity["graph_digest"]
        profile_path = generated / ("local-profile-" + layout + ".json")
        write_json(profile_path, profile)
        exports[layout] = {
            "layout": layout,
            "roles": roles,
            "node_count": canonical["node_count"],
            "node_count_per_layer": canonical["node_count_per_layer"],
            "facts_digest": canonical_digest(facts),
            "catalog": catalog_path.name,
            "catalog_digest": "sha256:" + file_sha256(catalog_path),
            "local_profile": profile_path.name,
            "state_slots_per_role": {role: len(state_inputs[role])
                                     for role in roles},
            "boundary_outputs": list(catalog["splitter"]["boundary_outputs"]),
            "artifact_digests_by_role": {
                role: catalog["splitter"]["artifact_digests_by_role"][role]
                for role in roles},
            "fragment_digests_by_role": catalog["splitter"]["fragment_digests_by_role"],
            "layout_receipt": canonical_digest({
                "layout": layout,
                "facts_digest": canonical_digest(facts),
                "roles": roles,
                "layer_cut": catalog["splitter"].get("layer_cut"),
                "boundary_outputs": catalog["splitter"]["boundary_outputs"],
                "state_inputs": state_inputs,
                "state_outputs": state_outputs,
                "model_manifest_digest": model_manifest_digest,
            }),
            "state_input_order": [item[2] for item in ordered_states],
        }
    index = {
        "schema": "ndnsf.spec272.deepseek_v41_toy.catalog_export/1",
        "generated_by": "tests/fixtures/spec272/export_catalog.py",
        "toy_version": TOY_VERSION,
        "seed": SEED,
        "source": {
            "file": inline_path.name,
            "bytes": inline_path.stat().st_size,
            "digest": "sha256:" + source_file_sha,
            "canonical_graph_digest": inline_identity["graph_digest"],
            "canonical_initializer_digest": inline_identity["initializer_digest"],
            "initializer_file": data_path.name,
            "initializer_bytes": data_path.stat().st_size,
            "initializer_digest": "sha256:" + source_data_sha,
            "node_count": canonical["node_count"],
            "node_count_per_layer": canonical["node_count_per_layer"],
            "boundary_outputs": list(canonical["boundary_outputs"]),
            "dropped_input_declarations": canonical["dropped_input_declarations"],
            "renamed_duplicate_nodes": canonical["renamed_duplicate_nodes"],
            "pruned_role1_nodes": canonical["pruned_role1_nodes"],
        },
        "asset": {
            "recipe": recipe_path.name,
            "recipe_digest": recipe_row["sha256"],
            "manifest": manifest_path.name,
            "manifest_digest": manifest_digest,
            "generation_options": "generation-options.json",
            "generation_options_digest": options_row["sha256"],
        },
        "layouts": exports,
    }
    rank_profile = None
    if "parallel_phases" in canonical:
        index["source"]["parallel_layout"] = reference["parallel_layout"]
        index["source"]["parallel_phases"] = canonical["parallel_phases"]
        base = "pp" if reference["parallel_layout"] == "tp-ep" else "full"
        ranked = read_json(generated / f"catalog-{base}.json")
        ranked["rank_source"] = {key: index["source"][key] for key in (
            "digest", "canonical_graph_digest", "canonical_initializer_digest", "node_count",
            "parallel_layout", "parallel_phases")}
        # The Producer can publish the base and ranked catalogs independently.
        # The immutable source name includes the identity of this physical graph.
        ranked["source"]["data_name"] += "/" + source_file_sha
        ranked["publication"]["artifact_root"] += "/rank"
        rank_path = generated / "catalog-rank.json"
        write_json(rank_path, ranked)
        index["rank_catalog"] = file_row(rank_path, generated)
        rank_profile = read_json(generated / f"local-profile-{base}.json")
        rank_profile["id"] = "deepseek-v41-toy-local-" + reference["parallel_layout"]
        rank_profile["catalog"] = index["rank_catalog"]
        rank_profile["providers"] = [
            {"roles": [f"{stage}/Tensor/Rank/{rank}"], "node": "local", "gpu_devices": []}
            for stage in ranked["splitter"]["roles"] for rank in range(2)]
        rank_profile["providerCapture"] = {
            f"provider-{2 * index}": capture
            for index, capture in enumerate(rank_profile["providerCapture"].values())}
        rank_artifacts = rank_reference_artifacts(
            reference["parallel_layout"], schedule, canonical["parallel_phases"])
        for provider, artifact in enumerate(rank_artifacts.values()):
            capture = rank_profile["providerCapture"].setdefault(f"provider-{provider}", {
                "capture-complete-kv-state": True,
                "capture-logits-output": [],
                "capture-max-request-bytes": ORACLE_CAPTURE_MAX_REQUEST_BYTES,
            })
            capture["capture-logits-output"].extend(artifact["rank_outputs"])
        from export_cpp_reference import export as export_reference
        rank_reference_dir = generated / "cpp_reference_rank"
        export_reference(generated, rank_reference_dir, rank_artifacts=rank_artifacts)
        index["rank_reference"] = file_row(rank_reference_dir / "index.json", generated)
        rank_profile_path = generated / "local-profile-rank.json"
        write_json(rank_profile_path, rank_profile)
        index["rank_profile"] = file_row(rank_profile_path, generated)
    if topology is not None:
        import configparser

        source = Path(topology).absolute()
        if source.is_symlink() or not source.is_file():
            raise ValueError("MiniNDN topology must be a regular file")
        source = source.resolve(strict=True)
        committed = generated / ("minindn-topology-" + source.name)
        committed.write_bytes(source.read_bytes())
        config = configparser.ConfigParser(delimiters=" ", allow_no_value=True)
        config.optionxform = str
        config.read(str(committed), encoding="utf-8")
        if not config.has_section("links") or not config.has_section("nodes"):
            raise ValueError("MININDN_TOPOLOGY_HOSTS_MISMATCH")
        hosts = [row.split(":", 1)[0].strip() for row in config.options("nodes")]
        profile_rows = {"pp": read_json(generated / "local-profile-pp.json")}
        if rank_profile is not None:
            profile_rows["rank"] = rank_profile
        topology_row = file_row(committed, generated)
        exported_minindn = False
        for kind, profile in profile_rows.items():
            if len(profile["providers"]) + 2 != len(hosts):
                continue
            variant = minindn_local_profile(profile, hosts, topology_row)
            variant_path = generated / f"local-profile-{kind}-minindn.json"
            write_json(variant_path, variant)
            index["minindn" if kind == "pp" else "rank_minindn"] = {
                "layout": kind,
                "topology_source": str(source), "topology": topology_row,
                "profile": variant_path.name, "profile_sha256": file_sha256(variant_path),
            }
            exported_minindn = True
        if not exported_minindn:
            raise ValueError("MININDN_TOPOLOGY_HOSTS_MISMATCH")
    write_json(generated / "catalog-files.json", index)
    return index


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generated", type=Path, default=DEFAULT_GENERATED)
    parser.add_argument("--check", action="store_true",
                        help="run check_catalog.py after exporting")
    parser.add_argument("--minindn-topology", type=Path,
                        help="also emit MiniNDN profiles with the matching Provider count")
    args = parser.parse_args(argv)
    generated = args.generated.absolute()
    if not (generated / "facts.json").is_file():
        print("EXPORT_FAILED: missing generated/facts.json; run "
              "generate_deepseek_v41_toy.py first", file=sys.stderr)
        return 2
    reference = read_json(generated / "facts.json")
    if reference.get("schema") != "ndnsf.spec272.deepseek_v41_toy.facts/1":
        print("EXPORT_FAILED: unexpected facts schema", file=sys.stderr)
        return 2
    try:
        index = export(generated, reference, args.minindn_topology)
        if "parallel_layout" not in reference:
            export(generated, reference, args.minindn_topology, cut=CROSS_GROUP_CUT)
    except ValueError as error:
        print("EXPORT_FAILED: " + str(error), file=sys.stderr)
        return 2
    print(json.dumps(index, indent=2, sort_keys=True))
    if args.check:
        import subprocess
        result = subprocess.run([sys.executable, str(HERE / "check_catalog.py"),
                                 "--generated", str(generated)])
        return result.returncode
    return 0


if __name__ == "__main__":
    sys.exit(main())
