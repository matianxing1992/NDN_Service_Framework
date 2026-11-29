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

  * ``catalog-full.json`` / ``catalog-pp.json`` -- versioned
    ``DEEPSEEK_V41`` native request catalogs (facts section, explicit
    ``node_mapping`` ownership, state tables, recipe, publication, splitter).
  * ``local-profile-full.json`` / ``local-profile-pp.json`` -- local profile
    with host platform, per-role Providers, two frozen turns and the exact
    digest-bound asset recipe/manifest/generation options.
  * ``asset-recipe-*.json`` / ``asset-manifest*.json`` -- sealed
    ``ndnsf-model-assets-v1`` package consumed by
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

Two source-shape facts are imposed by the maintained consumers, not invented
here:

 1. The host projection always encodes the request tensor bundle with the
    tensor name ``input_ids`` (``encode_native_input_bundle``) and the native
    DeepSeek generation gate requires that name to equal the sealed graph input
    (``facts.generation.tokenInputName``).  A whole-model FULL layout
    therefore exports a derived source where ``full.input_ids`` is renamed to
    ``input_ids`` -- one graph input name, no arithmetic change.
 2. The generic ONNX runner has no dead-declaration pass-through (see the T02
    note in tasks.md).  The maintained exporter declares one window cursor per
    layer but the graph consumes only the first cursor of each role export, so
    the derived sources drop exactly those unconsumed input *declarations*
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
MAX_NEW_TOKENS = {"main": 4, "short": 3}
PROMPT_TOKENS = [0, 3, 7, 11, 19, 23, 5]
SHORT_PROMPT_TOKENS = [0]
GENERATION_IDS = ["0123456789abcdef0123456789abcdef",
                  "fedcba9876543210fedcba9876543210"]

#: The FULL toy deployment is the Spec272 tensor-level oracle target: the
#: Provider captures complete epoch state plus the named graph outputs the
#: independent reference compares.  The result head is renamed ``logits`` in
#: the assembled role; every other name is a frozen graph output.  The cap
#: bounds one request well above the measured capture (189 KB) while rejecting
#: an unbounded stream.
ORACLE_CAPTURE_LOGITS_OUTPUTS = (
    "logits", "full.epoch_output.h", "full.epoch_output.pre_mix",
    "full.layer1.window_cursor.next", "full.layer2.window_cursor.next",
    "full.layer3.window_cursor.next", "full.layer4.window_cursor.next",
    "full.layer5.window_cursor.next", "full.layer6.window_cursor.next",
    "full.layer7.window_cursor.next",
)
#: The two-Provider pipeline deployment compares the same frozen state and
#: output tensors, but each Provider produces only its own stage's ports.  The
#: reference exports the embedding stage boundary from ``role0`` and the head
#: from ``role1``; the per-layer window cursors of layers whose cursor is not a
#: declared state input travel as present-only outputs, exactly like the FULL
#: case.  The assembled egress artifact exposes the head as ``logits``.
ORACLE_CAPTURE_ROLE_OUTPUTS = {
    ROLE0: (
        # The merged deployment graph renames the embedding handoff to the
        # consuming role's input name, so that is the output name the first
        # Provider's assembled artifact exposes and the capture must record.
        "role1.epoch_input.h", "role1.epoch_input.pre_mix",
        "role0.layer1.window_cursor.next", "role0.layer2.window_cursor.next",
        "role0.layer3.window_cursor.next",
    ),
    ROLE1: (
        "logits",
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
# ONNX derivations: host-compatible source, merge, external data
# ---------------------------------------------------------------------------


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


def ends_with(value: str, suffix: str) -> bool:
    return value.endswith(suffix)


def output_owner_layer(name: str, layer_begin: int, layer_end: int,
                       highest_engram: int) -> int:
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
        return highest_engram
    if "epoch_output." in name or "epoch_input." in name:
        return layer_end - 1
    if ends_with(name, "logits"):
        return layer_end - 1
    raise ValueError("cannot derive the owning layer of graph output '" + name + "'")


def role_ownership(model, layer_begin: int, layer_end: int,
                   highest_engram: int):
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
                                   highest_engram)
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
            raise ValueError("in-layer node has no layer owner")
        layer_by_ordinal[ordinal] = owner
    for ordinal, owner in output_owner.items():
        if ordinal < first_tail:
            raise ValueError("tail output Identity is not at the graph tail")
        layer_by_ordinal[ordinal] = owner
    ordinals_by_layer = [[] for _ in range(layer_end - layer_begin)]
    for ordinal in sorted(layer_by_ordinal):
        ordinals_by_layer[layer_by_ordinal[ordinal] - layer_begin].append(ordinal)
    return ordinals_by_layer


def merge_role_artifacts(role0, role1):
    """Merge the two role exports into the single PP source graph.

    Only the shared request token input and the stage handoff are unified; every
    other colliding tensor keeps its exported identity (role1 private tensors
    are prefixed) so the merged graph has one producer per tensor.
    """
    rename_tensor(role0, "role0.input_ids", TOKEN_INPUT)
    rename_tensor(role1, "role1.input_ids", TOKEN_INPUT)
    rename_tensor(role0, "role0.epoch_output.h", "role1.epoch_input.h")
    rename_tensor(role0, "role0.epoch_output.pre_mix", "role1.epoch_input.pre_mix")

    role0_names = set()
    for node in role0.graph.node:
        for output in node.output:
            if output:
                role0_names.add(output)
    role0_names.update(value.name for value in role0.graph.input)
    role0_names.update(initializer.name for initializer in role0.graph.initializer)
    renames = {}
    for node in role1.graph.node:
        for output in node.output:
            if output and output in role0_names:
                renames.setdefault(output, "r1/" + output)
    if renames:
        for node in role1.graph.node:
            for index, name in enumerate(node.input):
                node.input[index] = renames.get(name, name)
            for index, name in enumerate(node.output):
                node.output[index] = renames.get(name, name)
        for value in role1.graph.output:
            value.name = renames.get(value.name, value.name)

    first_names = {initializer.name for initializer in role0.graph.initializer}
    initializer_renames = {}
    for initializer in role1.graph.initializer:
        if initializer.name in first_names:
            initializer_renames.setdefault(initializer.name,
                                           initializer.name + "/role1")
    if initializer_renames:
        for node in role1.graph.node:
            for index, name in enumerate(node.input):
                node.input[index] = initializer_renames.get(name, name)
        for initializer in role1.graph.initializer:
            initializer.name = initializer_renames.get(initializer.name,
                                                       initializer.name)

    ownership0 = role_ownership(role0, 0, 4, 1)
    ownership1 = role_ownership(role1, 4, 8, 4)

    merged = onnx.ModelProto()
    merged.ir_version = role0.ir_version
    for opset in role0.opset_import:
        merged.opset_import.add().CopyFrom(opset)
    graph = merged.graph
    graph.name = "spec272-deepseek-toy-merged-source"
    produced = set()
    initializer_bytes: dict[str, bytes] = {}
    for model in (role0, role1):
        for node in model.graph.node:
            graph.node.add().CopyFrom(node)
            produced.update(name for name in node.output if name)
        for initializer in model.graph.initializer:
            wire = initializer.SerializeToString(deterministic=True)
            known = initializer_bytes.get(initializer.name)
            if known is not None:
                if known != wire:
                    raise ValueError("merged role artifacts disagree on initializer '" +
                                     initializer.name + "'")
                continue
            initializer_bytes[initializer.name] = wire
            graph.initializer.add().CopyFrom(initializer)
    role0_nodes = len(role0.graph.node)
    input_names = set()
    for model in (role0, role1):
        for value in model.graph.input:
            if value.name in input_names or value.name in produced:
                continue
            input_names.add(value.name)
            graph.input.add().CopyFrom(value)
    output_names = set()
    for model in (role0, role1):
        for value in model.graph.output:
            if value.name in output_names:
                continue
            output_names.add(value.name)
            graph.output.add().CopyFrom(value)
    for name in output_names:
        if name not in produced:
            raise ValueError("merged graph output '" + name + "' has no producer")
    return merged, (ownership0, role0_nodes, ownership1)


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


def build_facts(reference: dict, schedule: list, node_ids: list,
                token_input: str, split_engram: bool) -> dict:
    """Versioned ``deepseek_v41`` facts section of one layout."""
    artifacts = reference["artifacts"]
    engram_tail_layer = ENGRAM_LAYERS
    if split_engram:
        # Pipeline layout keeps one role-local Engram tail per role, owned by
        # the highest Engram layer of that role.
        engram_tail_layer = ENGRAM_LAYERS
    else:
        # The whole-model export shares one physical Engram tail across both
        # Engram layers; only the highest layer owns its successor.
        engram_tail_layer = [ENGRAM_LAYERS[-1]]
    layers = []
    for entry in schedule:
        index = entry["index"]
        artifact = "role0" if index < PIPELINE_CUT else "role1"
        artifact_name = "full" if not split_engram else artifact
        prefix = "%s.layer%d." % (artifact_name, index)
        slots = []
        for slot in artifacts[artifact_name]["state_slots"]:
            name = slot["name"]
            if name.startswith(prefix):
                suffix = name[len(prefix):]
                keep_cursor = index in (0, PIPELINE_CUT) if split_engram else index == 0
                if suffix == "window_cursor" and not keep_cursor:
                    continue
                slot_entry = {
                    "name": "layer%d.%s" % (index, suffix),
                    "dtype": slot["dtype"],
                    "shape": slot["shape"],
                    "validRegion": valid_region(suffix, slot["shape"], index),
                }
                # The historical canonical form omits the all-zero default;
                # only a declared non-zero first-epoch value is exported.
                init = slot.get("init")
                if init is not None and init.get("kind", "zeros") != "zeros":
                    slot_entry["init"] = dict(init)
                slots.append(slot_entry)
            elif name == artifact_name + ".engram_tail":
                owner = 1 if artifact == "role0" else 4
                if split_engram and index == owner:
                    slot_entry = {
                        "name": "layer%d.engram_tail" % index,
                        "dtype": slot["dtype"],
                        "shape": slot["shape"],
                        "validRegion": {"kind": "prefix-tail",
                                        "capacity": ENGRAM_TAIL_CAPACITY,
                                        "ratio": 0},
                    }
                    init = slot.get("init")
                    if init is not None and init.get("kind", "zeros") != "zeros":
                        slot_entry["init"] = dict(init)
                    slots.append(slot_entry)
                elif not split_engram and index == ENGRAM_LAYERS[-1]:
                    slot_entry = {
                        "name": "layer%d.engram_tail" % index,
                        "dtype": slot["dtype"],
                        "shape": slot["shape"],
                        "validRegion": {"kind": "prefix-tail",
                                        "capacity": ENGRAM_TAIL_CAPACITY,
                                        "ratio": 0},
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
            "nodes": node_ids[index],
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
            "tokenInputName": token_input,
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


def state_table(reference: dict, schedule: list, layout: str):
    """semantic facts slot -> physical input/output tensors and role order."""
    artifacts = reference["artifacts"]
    state_inputs, state_outputs = {}, {}
    ordered = []  # (role, semantic, physical_input, physical_output, dtype, shape)
    if layout == "full":
        role = FULL_ROLE
        state_inputs[role], state_outputs[role] = {}, {}
        artifact = artifacts["full"]
        by_name = {slot["name"]: slot for slot in artifact["state_slots"]}
        for entry in schedule:
            index = entry["index"]
            prefix = "full.layer%d." % index
            for slot in artifact["state_slots"]:
                name = slot["name"]
                if name.startswith(prefix):
                    suffix = name[len(prefix):]
                    if suffix == "window_cursor" and index != 0:
                        continue
                    semantic = "layer%d.%s" % (index, suffix)
                    state_inputs[role][semantic] = [name]
                    state_outputs[role][semantic] = [slot["successor"]]
                    ordered.append((role, semantic, name, slot["successor"],
                                    slot["dtype"], slot["shape"]))
                elif name == "full.engram_tail" and index == ENGRAM_LAYERS[-1]:
                    semantic = "layer%d.engram_tail" % index
                    state_inputs[role][semantic] = [name]
                    state_outputs[role][semantic] = [slot["successor"]]
                    ordered.append((role, semantic, name, slot["successor"],
                                    slot["dtype"], slot["shape"]))
    else:
        for role_name, begin, end, artifact_name in (
                (ROLE0, 0, 4, "role0"), (ROLE1, 4, 8, "role1")):
            state_inputs[role_name], state_outputs[role_name] = {}, {}
            artifact = artifacts[artifact_name]
            for index in range(begin, end):
                entry = schedule[index]
                prefix = "%s.layer%d." % (artifact_name, index)
                for slot in artifact["state_slots"]:
                    name = slot["name"]
                    if name.startswith(prefix):
                        suffix = name[len(prefix):]
                        if suffix == "window_cursor" and index not in (0, 4):
                            continue
                        semantic = "layer%d.%s" % (index, suffix)
                    elif name == artifact_name + ".engram_tail":
                        owner = 1 if artifact_name == "role0" else 4
                        if index != owner:
                            continue
                        semantic = "layer%d.engram_tail" % index
                    else:
                        continue
                    state_inputs[role_name][semantic] = [name]
                    state_outputs[role_name][semantic] = [slot["successor"]]
                    ordered.append((role_name, semantic, name, slot["successor"],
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


def model_descriptor(layout: str, identity: dict) -> dict:
    adapter = dict(ADAPTER)
    for field, domain in ADAPTER_SCHEMA_DOMAINS.items():
        adapter[field] = digest_text(domain)
    source_identity = identity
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
        "graph_digest": identity["graph_digest"],
        "model_format": "onnx",
        "precision": "fp32",
        "adapter": adapter,
        "source_revision": REVISION,
    }


def build_catalog(layout: str, descriptor: dict, source_row: dict,
                  facts: dict, mapping: dict, state_inputs: dict,
                  state_outputs: dict, model_manifest_digest: str) -> dict:
    full = layout == "full"
    roles = [FULL_ROLE] if full else [ROLE0, ROLE1]
    splitter = {
        "kind": "DEEPSEEK_V41",
        "roles": roles,
        "input_ingress_role": roles[0],
        "result_egress_role": roles[-1],
        "boundary_outputs": [] if full else
            ["role1.epoch_input.h", "role1.epoch_input.pre_mix"],
        "facts_digest": canonical_digest(facts),
        "artifact_digests_by_role": {role: [artifact_digest] for role, artifact_digest
                                     in source_row["artifact_digests"].items()},
        "fragment_digests_by_role": {
            role: canonical_digest({
                "layout": layout,
                "role": role,
                "graph_digest": descriptor["graph_digest"],
                "state_inputs": sorted(state_inputs[role].items()),
                "state_outputs": sorted(state_outputs[role].items()),
                "layers": [0, 8] if full else
                          ([0, PIPELINE_CUT] if role == ROLE0
                           else [PIPELINE_CUT, 8]),
            }) for role in roles},
        "resources_by_role": {role: dict(RESOURCE_PROFILE) for role in roles},
    }
    if not full:
        splitter["layer_cut"] = PIPELINE_CUT
    catalog = {
        "schema": "ndnsf-di-native-request-catalog-v1",
        "model": descriptor,
        "source": {
            "data_name": "/ndnsf/spec272/deepseek-v41-toy/source/" + layout,
            "file": source_row["file"],
            "bytes": source_row["bytes"],
            "digest": source_row["digest"],
            "canonical_graph_digest": descriptor["graph_digest"],
            "model_manifest_digest": model_manifest_digest,
            # A catalog source without a pinned initializer object is an
            # inline-initializer graph.  The native reader computes the
            # canonical initializer content identity from the graph bytes; it
            # never needs a second object, and keeping one declared would make
            # the runtime require the object the inline graph does not use.
            **({"initializer_file": source_row["initializer_file"],
                "initializer_bytes": source_row["initializer_bytes"],
                "initializer_digest": source_row["initializer_digest"]}
               if "initializer_file" in source_row else {}),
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
            "artifact_root": "/ndnsf/spec272/deepseek-v41-toy/artifacts/" + layout,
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


def model_manifest(layout: str, source_row: dict) -> dict:
    return {
        "schema": "ndnsf.spec272.deepseek_v41_toy.model_manifest/1",
        "layout": layout,
        "toy_version": TOY_VERSION,
        "seed": SEED,
        "model_name": MODEL_NAME,
        "source_revision": REVISION,
        "files": {
            source_row["file"]: source_row["digest"][len("sha256:"):],
            source_row["initializer_file"]:
                source_row["initializer_digest"][len("sha256:"):],
        },
    }


def asset_recipe(layout: str, source_row: dict, tokenizer_row: dict) -> dict:
    return {
        "assetId": MODEL_NAME + "-" + layout,
        "recipeVersion": 1,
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
             "note": "the catalog source keeps every initializer inline so the "
                     "provider's assembled role model is self-contained; a "
                     "normalized initializer artifact is committed separately "
                     "for the asset package identity and is not pinned by the "
                     "catalog source"},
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


def local_profile(layout: str, recipe_row: dict, catalog_row: dict,
                  options_row: dict, roles: list) -> dict:
    full = layout == "full"
    if full:
        providers = [{"roles": [FULL_ROLE], "node": "local", "gpu_devices": []}]
        nodes = [{"id": "local", "host": "local", "cpus": 8, "gpu_devices": []}]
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
        # The local FULL deployment feeds the Spec272 tensor-level oracle, so
        # its Provider profile declares the bounded capture it needs instead of
        # requiring a post-prepare injection into deployment.json.
        profile["providerCapture"] = {
            "provider-0": {
                "capture-complete-kv-state": True,
                "capture-logits-output": list(ORACLE_CAPTURE_LOGITS_OUTPUTS),
                "capture-max-request-bytes": ORACLE_CAPTURE_MAX_REQUEST_BYTES,
            },
        }
    else:
        # The pipeline deployment's oracle compares each Provider's own stage
        # artifact, so both Providers declare their bounded complete-state and
        # named-output capture; no whole-model Provider exists to own it.
        profile["providerCapture"] = {
            "provider-" + str(index): {
                "capture-complete-kv-state": True,
                "capture-logits-output": list(ORACLE_CAPTURE_ROLE_OUTPUTS[role]),
                "capture-max-request-bytes": ORACLE_CAPTURE_MAX_REQUEST_BYTES,
            }
            for index, role in enumerate(roles)
        }
    if not full:
        del profile["providers"][0]["node"]
        # Host platform shares one node; both Providers stay on it and the Ops
        # device mutual-exclusion rule still owns admission.
        profile["providers"][0]["node"] = "local"
        profile["providers"][1]["node"] = "local"
    return profile


#: Point-to-point MiniNDN placement used by the T03 two-Provider run. The
#: topology hosts are fixed so the generated profile cannot silently bind a
#: different graph; the committed topology bytes are copied into `generated/`
#: and digest-bound from the profile.
MININDN_HOSTS = ("requester", "provider0", "provider1", "router")
MININDN_PROVIDER_NODES = ("provider0", "provider1")
MININDN_ACTOR_NODES = {"controller": "router", "authority": "router",
                       "repo": "router", "requester": "requester"}


def minindn_local_profile(profile: dict, generated: Path, topology_row: dict,
                          topology_source: Path) -> dict:
    """Project the frozen PP profile onto the MiniNDN four-host topology.

    Only the placement fields change: platform, Provider nodes and node table.
    The frozen turns, budgets, request identities and asset commitments stay
    byte-identical to `local-profile-pp.json`.
    """
    import configparser

    committed = generated / topology_row["path"]
    config = configparser.ConfigParser(delimiters=" ", allow_no_value=True)
    config.optionxform = str
    config.read(str(committed), encoding="utf-8")
    hosts = [row.split(":", 1)[0].strip() for row in config.options("nodes")]
    if sorted(hosts) != sorted(MININDN_HOSTS) or not config.has_section("links"):
        raise ValueError("MININDN_TOPOLOGY_HOSTS_MISMATCH")
    variant = json.loads(json.dumps(profile))
    variant["id"] = profile["id"] + "-minindn"
    variant["platform"] = {
        "kind": "minindn",
        "topology": dict(topology_row),
        "default_node": "router",
        "actor_nodes": dict(MININDN_ACTOR_NODES),
    }
    if len(variant["providers"]) != 2:
        raise ValueError("MININDN_REQUIRES_TWO_PROVIDERS")
    for row, node in zip(variant["providers"], MININDN_PROVIDER_NODES):
        row["node"] = node
        row["gpu_devices"] = []
    variant["nodes"] = [{"id": host, "host": host, "cpus": 8, "gpu_devices": []}
                        for host in MININDN_HOSTS]
    return variant


# ---------------------------------------------------------------------------
# Main export
# ---------------------------------------------------------------------------


def export_layout(layout: str, generated: Path, reference: dict,
                  schedule: list, tokenizer_row: dict) -> dict:
    full = layout == "full"
    inline_name = ("deepseek_v41_toy_full_t03.onnx" if full else
                   "deepseek_v41_toy_pp_t03.onnx")
    data_name = ("deepseek_v41_toy_full_t03_ext.data" if full else
                 "deepseek_v41_toy_pp_t03_ext.data")
    inline_path = generated / inline_name
    stem = inline_name[:-len(".onnx")]
    external_path = generated / (stem + "_ext.onnx")

    if full:
        model = onnx.load(str(generated / reference["artifacts"]["full"]["file"]))
        rename_tensor(model, "full.input_ids", TOKEN_INPUT)
        # The production egress contract names the sampled logits tensor
        # `logits`; the T01 fixture prefixes every tensor with its artifact so
        # the reference can compare artifacts side by side.
        rename_tensor(model, "full.logits", "logits")
        dropped = drop_unconsumed_inputs(model)
        write_bytes(inline_path, model.SerializeToString())
        ordinals = role_ownership(model, 0, 8, ENGRAM_LAYERS[-1])
        roles = [FULL_ROLE]
    else:
        role0 = onnx.load(str(generated / reference["artifacts"]["role0"]["file"]))
        role1 = onnx.load(str(generated / reference["artifacts"]["role1"]["file"]))
        merged, (ownership0, offset, ownership1) = merge_role_artifacts(role0, role1)
        rename_tensor(merged, "role1.logits", "logits")
        dropped = drop_unconsumed_inputs(merged)
        write_bytes(inline_path, merged.SerializeToString())
        ordinals = [[] for _ in range(LAYER_COUNT)]
        for layer in range(4):
            ordinals[layer].extend(ownership0[layer])
        for layer in range(4):
            ordinals[layer + 4].extend(offset + value for value in ownership1[layer])
        for layer, values in enumerate(ordinals):
            ordinals[layer] = sorted(values)
        roles = [ROLE0, ROLE1]
    node_ids = node_ids_by_layer(ordinals)
    mapping = node_mapping(ordinals)
    total_nodes = sum(len(values) for values in ordinals)
    source_model = model if full else merged
    if total_nodes != len(source_model.graph.node):
        raise ValueError("explicit ownership does not cover every source node")

    # The catalog source keeps every initializer inline.  The native ONNX reader
    # computes the canonical initializer content identity from those bytes, and
    # the provider's assembled role then stays a self-contained inline model
    # that ONNX Runtime can load.  (A source whose shape-critical constants are
    # external makes ORT's shape inference fail with "Cannot parse data from
    # external tensors".)  The asset package keeps one normalized initializer
    # object as a separate committed artifact for asset identity only; the
    # catalog does not pin it, so no actor is told to load it.
    inline_identity = canonical_onnx_identity(inline_path)
    save_external(source_model, external_path, data_name)
    external_identity = canonical_onnx_identity(external_path)
    if external_identity["graph_digest"] != inline_identity["graph_digest"] or \
            external_identity["initializer_digest"] != inline_identity["initializer_digest"]:
        raise ValueError("external-data asset changed the canonical ONNX identity")
    data_path = generated / data_name
    if not data_path.is_file():
        raise ValueError("normalized initializer asset was not written")

    source_file_sha = file_sha256(inline_path)
    source_data_sha = file_sha256(data_path)
    token_input = TOKEN_INPUT
    facts_section = build_facts(reference, schedule, node_ids, token_input,
                                split_engram=not full)
    state_inputs, state_outputs, ordered_states = state_table(
        reference, schedule, layout)
    descriptor = model_descriptor(layout, {
        "source_digest": "sha256:" + source_file_sha,
        "graph_digest": inline_identity["graph_digest"],
        "initializer_digest": inline_identity["initializer_digest"],
    })
    model_manifest_value = model_manifest(layout, {
        "file": inline_path.name,
        "digest": "sha256:" + source_file_sha,
        "initializer_file": data_path.name,
        "initializer_digest": "sha256:" + source_data_sha,
    })
    model_manifest_path = generated / ("model-manifest-" + layout + ".json")
    write_json(model_manifest_path, model_manifest_value)
    model_manifest_digest = file_digest(model_manifest_path)

    # The declared per-role artifact identity commits to the exported bytes the
    # role is assembled from: the derived whole-region graph for FULL, and the
    # two exported role artifacts for the pipeline layout.
    if full:
        artifact_digests = {FULL_ROLE: file_digest(inline_path)}
    else:
        artifact_digests = {
            ROLE0: file_digest(generated / reference["artifacts"]["role0"]["file"]),
            ROLE1: file_digest(generated / reference["artifacts"]["role1"]["file"]),
        }
    catalog = build_catalog(
        layout, descriptor, {
            "file": inline_path.name,
            "bytes": inline_path.stat().st_size,
            "digest": "sha256:" + source_file_sha,
            "artifact_digests": artifact_digests,
        }, facts_section, mapping, state_inputs, state_outputs,
        model_manifest_digest)
    catalog_path = generated / ("catalog-" + layout + ".json")
    write_json(catalog_path, catalog)
    catalog_row = file_row(catalog_path, generated)

    options = generation_options(facts_section, ordered_states)
    options_path = generated / ("generation-options-" + layout + ".json")
    write_json(options_path, options)
    options_row = file_row(options_path, generated)

    recipe = asset_recipe(layout, {
        "file": inline_path.name,
        "bytes": inline_path.stat().st_size,
        "digest": "sha256:" + source_file_sha,
        "initializer_file": data_path.name,
        "initializer_bytes": data_path.stat().st_size,
        "initializer_digest": "sha256:" + source_data_sha,
    }, tokenizer_row)
    recipe_path = generated / ("asset-recipe-" + layout + ".json")
    write_json(recipe_path, recipe)
    recipe_row = file_row(recipe_path, generated)
    manifest = sealed_manifest(recipe)
    manifest_path = generated / ("asset-manifest.json" if full else
                                 "asset-manifest-pp.json")
    write_json(manifest_path, manifest)

    profile = local_profile(layout, recipe_row, catalog_row, options_row, roles)
    profile["canonicalGraphIdentity"] = inline_identity["graph_digest"]
    profile_path = generated / ("local-profile-" + layout + ".json")
    write_json(profile_path, profile)

    return {
        "layout": layout,
        "source_file": inline_path.name,
        "source_inline_file": inline_path.name,
        "initializer_file": data_path.name,
        "source_digest": "sha256:" + source_file_sha,
        "initializer_digest": "sha256:" + source_data_sha,
        "canonical_graph_digest": inline_identity["graph_digest"],
        "canonical_initializer_digest": inline_identity["initializer_digest"],
        "inline_graph_digest": inline_identity["graph_digest"],
        "inline_initializer_digest": inline_identity["initializer_digest"],
        "node_count": total_nodes,
        "node_count_per_layer": [len(values) for values in ordinals],
        "dropped_input_declarations": dropped,
        "catalog": str(catalog_path.relative_to(HERE)),
        "catalog_digest": "sha256:" + file_sha256(catalog_path),
        "asset_manifest": str(manifest_path.relative_to(HERE)),
        "asset_manifest_digest": file_digest(manifest_path),
        "local_profile": str(profile_path.relative_to(HERE)),
        "roles": roles,
        "state_slots_per_role": {role: len(state_inputs[role]) for role in roles},
        "facts_digest": catalog["splitter"]["facts_digest"],
        "model_name": MODEL_NAME,
        "revision": REVISION,
    }


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generated", type=Path, default=DEFAULT_GENERATED)
    parser.add_argument("--check", action="store_true",
                        help="run check_catalog.py after exporting")
    parser.add_argument("--minindn-topology", type=Path,
                        help="also emit local-profile-pp-minindn.json bound to this "
                             "point-to-point topology (host profiles unchanged)")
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
    schedule = layer_schedule(reference)

    tokenizer_path = generated / "tokenizer.json"
    write_json(tokenizer_path, TOKENIZER_OBJECT)
    tokenizer_row = file_row(tokenizer_path, generated)
    # The T01 README's tokenizer role is named `tokenizer`; the host only
    # requires recipe.files.tokenizer.
    exports = [export_layout(layout, generated, reference, schedule, tokenizer_row)
               for layout in ("full", "pp")]
    index = {
        "schema": "ndnsf.spec272.deepseek_v41_toy.catalog_export/1",
        "generated_by": "tests/fixtures/spec272/export_catalog.py",
        "toy_version": TOY_VERSION,
        "seed": SEED,
        "layouts": {item["layout"]: item for item in exports},
    }
    if args.minindn_topology is not None:
        source = Path(args.minindn_topology).absolute()
        if source.is_symlink() or not source.is_file():
            print("EXPORT_FAILED: MiniNDN topology must be a regular file",
                  file=sys.stderr)
            return 2
        source = source.resolve(strict=True)
        committed = generated / ("minindn-topology-" + source.name)
        committed.write_bytes(source.read_bytes())
        variant = minindn_local_profile(
            read_json(generated / "local-profile-pp.json"), generated,
            file_row(committed, generated), source)
        variant_path = generated / "local-profile-pp-minindn.json"
        write_json(variant_path, variant)
        index["minindn"] = {
            "layout": "pp",
            "topology_source": str(source),
            "topology": file_row(committed, generated),
            "profile": str(variant_path.relative_to(HERE)),
            "profile_sha256": file_sha256(variant_path),
        }
    write_json(generated / "catalog-files.json", index)
    print(json.dumps(index, indent=2, sort_keys=True))
    if args.check:
        import subprocess
        result = subprocess.run([sys.executable, str(HERE / "check_catalog.py"),
                                 "--generated", str(generated)])
        return result.returncode
    return 0


if __name__ == "__main__":
    sys.exit(main())
