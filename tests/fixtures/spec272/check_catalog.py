#!/usr/bin/env python3
"""Offline structural and numeric check of the exported Spec272 catalogs.

The T03 deployment inputs must satisfy the *native* C++ readers, but a C++
build is not part of this fixture gate.  This checker re-reads the generated
ONNX graphs with the ``onnx`` package and asserts the JSON contracts the native
readers enforce, plus the C3 same-source contract of the two layouts:

  * one canonical source graph and one sealed model/asset manifest serve both
    the FULL single-role layout and the two-role pipeline layout: the source
    file digest, canonical graph digest, canonical initializer content digest
    and model manifest digest are identical, while the layout content,
    fragment, artifact and role receipts differ;
  * the pipeline ``boundary_outputs`` are exactly the tensors that cross the
    one legal whole-layer cut of the canonical graph (including the explicit
    shared-Engram-tail epoch tensor), and the FULL layout has none;
  * every facts state slot binds the canonical physical tensor of its layer
    interval; both layouts bind the same canonical tensors;
  * the catalog parses and its top-level/recipe/publication/splitter keys match
    ``NativeRequestCatalog``'s accepted shape;
  * the versioned ``deepseek_v41`` facts section has the exact field set and
    the invariants of ``DeepSeekV41Facts::validate`` (layer schedule, state
    slot valid regions, producers, Engram layers, generation contract, legal
    whole-layer cuts);
  * ``node_mapping`` covers every source ordinal exactly once, no ordinal is
    mapped twice, every facts-layer node exists, per-layer ordinals are sorted,
    every tensor edge runs from an equal-or-earlier semantic node to a later one
    (``checkedSemanticNodes``), and tail output ``Identity`` nodes are owned by
    the layer their tensor name declares;
  * a second export into an empty directory is byte-identical (deterministic
    re-export), and the canonical source executed through ONNX Runtime still
    matches the frozen independent ``cpp_reference`` oracle for both layouts
    (every epoch, valid state regions, logits and greedy tokens);
  * every committed digest is recomputed from the bytes it names (source ONNX,
    normalized initializer object, model/asset manifests, facts canonical
    digest, canonical ONNX graph identity).

Run with the fixture interpreter (onnx/onnxruntime/numpy already installed):

    PYTHONDONTWRITEBYTECODE=1 \
      /home/tma1/.cache/ndnsf/spec261/integration.bGpgKVHY/assets/yolo-export/bin/python \
      tests/fixtures/spec272/check_catalog.py --generated tests/fixtures/spec272/generated
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path

import onnx
from onnx import TensorProto

HERE = Path(__file__).resolve().parent
DEFAULT_GENERATED = HERE / "generated"
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import export_catalog as exporter  # noqa: E402  (canonical identity parity)

#: ONNX element type -> canonical tensor dtype label used by the catalog facts.
ONNX_DTYPES = {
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
    TensorProto.BFLOAT16: "bfloat16",
}

FACTS_SCHEMA = "ndnsf-di-deepseek-v41-facts-v1"
CATALOG_SCHEMA = "ndnsf-di-native-request-catalog-v1"
PROFILE_SCHEMA = "ndnsf-experiment-local-profile-v1"

FACT_ROOT_KEYS = {"schema", "adapterId", "modelName", "revision", "layerCount",
                  "hiddenSize", "engram", "generation", "nonModelInputMaxBytes",
                  "nonModelInputMaxTensors", "layers", "legalWholeLayerCuts"}
FACT_LAYER_KEYS = {"index", "attention", "compression", "engram", "nodes",
                   "kvProducer", "indexKProducer", "candidateMaskProducer",
                   "indexSource", "candidateSource", "candidateConsumer",
                   "stateSlots"}
FACT_SLOT_KEYS = {"name", "dtype", "shape", "validRegion"}
FACT_SLOT_INIT_KEY = "init"
INTEGER_DTYPES = {"int64", "int32", "int8", "uint8"}
FLOATING_DTYPES = {"float32", "float16", "bfloat16"}
FACT_REGION_KEYS = {"kind", "capacity", "ratio"}
FACT_GENERATION_KEYS = {"tokenInputName", "vocabularySize", "eosTokenIds",
                        "positionInputPolicy", "maxContextTokens"}

RECIPE_KEYS = {"artifact_profile_digest", "assembler_descriptor_digest",
               "backend_abi", "precision", "quantization", "layout",
               "padding", "protection_epoch", "max_source_bytes",
               "max_assembled_bytes", "max_nodes"}
SOURCE_KEYS = {"data_name", "digest", "model_manifest_digest",
               "canonical_graph_digest"}
MODEL_KEYS = {"model_name", "content_digest", "semantics_digest", "graph_digest",
              "model_format", "precision", "adapter", "source_revision"}
ADAPTER_KEYS = {"name", "version", "state_digest", "abi", "model_formats",
                "tasks", "backends", "precisions", "input_schema_digest",
                "options_schema_digest", "result_schema_digest",
                "graph_schema_digest", "split_schema_digest",
                "state_schema_digest", "graph_inspectable", "splittable",
                "deterministic_analysis"}

FULL_SPLITTER_KEYS = {"kind", "roles", "input_ingress_role", "result_egress_role",
                      "boundary_outputs", "facts_digest",
                      "artifact_digests_by_role", "fragment_digests_by_role",
                      "resources_by_role"}
PP_SPLITTER_KEYS = FULL_SPLITTER_KEYS | {"layer_cut"}
RESOURCE_KEYS = {"backends", "weight_bytes", "workspace_bytes", "kv_bytes",
                 "activation_bytes", "transient_bytes", "safety_margin"}

LOCAL_BUDGET_FIELDS = ("maxPreparedBytes", "conversationRetentionMs",
                       "requestTimeoutMs", "permissionWaitMs", "noProgressMs",
                       "publicationMarginBytes", "storageBytes", "bootstrapMs",
                       "largeDataImsLimit")


class CheckFailure(Exception):
    pass


class Checker:
    def __init__(self, generated: Path):
        self.generated = generated
        self.failures: list[str] = []
        self.checks = 0
        self.notes: list[str] = []
        self.index: dict = {}

    # -- helpers -----------------------------------------------------------
    def check(self, condition, message: str) -> None:
        self.checks += 1
        if not condition:
            self.failures.append(message)

    def require(self, condition, message: str):
        if not condition:
            raise CheckFailure(message)

    def digest_of(self, data: bytes) -> str:
        return "sha256:" + hashlib.sha256(data).hexdigest()

    def file_digest(self, path: Path) -> str:
        return self.digest_of(path.read_bytes())

    def canonical(self, value) -> str:
        return json.dumps(value, sort_keys=True, separators=(",", ":"),
                          ensure_ascii=True)

    def canonical_digest(self, value) -> str:
        return self.digest_of(self.canonical(value).encode("utf-8"))

    def is_digest(self, value) -> bool:
        return (isinstance(value, str) and len(value) == 71 and
                value.startswith("sha256:") and
                all(character in "0123456789abcdef" for character in value[7:]))

    # -- facts -------------------------------------------------------------
    def check_generation(self, generation) -> None:
        self.check(isinstance(generation, dict) and
                   set(generation) == FACT_GENERATION_KEYS,
                   "generation: exact field set")
        token = generation.get("tokenInputName", "")
        self.check(isinstance(token, str) and token and
                   token not in ("attention_mask", "position_ids", "cache_position"),
                   "generation.tokenInputName: non-reserved string")
        vocabulary = generation.get("vocabularySize")
        self.check(isinstance(vocabulary, int) and not isinstance(vocabulary, bool)
                   and vocabulary > 0, "generation.vocabularySize: positive int")
        eos = generation.get("eosTokenIds")
        self.check(isinstance(eos, list) and eos and
                   all(isinstance(value, int) and not isinstance(value, bool)
                       for value in eos), "generation.eosTokenIds: int array")
        if isinstance(eos, list) and isinstance(vocabulary, int):
            self.check(len(eos) == len(set(eos)) and eos == sorted(eos),
                       "generation.eosTokenIds: sorted and unique")
            self.check(all(0 <= value < vocabulary for value in eos),
                       "generation.eosTokenIds: inside the vocabulary")
        self.check(generation.get("positionInputPolicy") == "",
                   "generation.positionInputPolicy: graph-internal (empty)")
        context = generation.get("maxContextTokens")
        self.check(isinstance(context, int) and not isinstance(context, bool)
                   and context > 0, "generation.maxContextTokens: positive int")

    def check_facts(self, facts, label: str):
        self.check(isinstance(facts, dict), label + ": facts object")
        self.check(set(facts) == FACT_ROOT_KEYS, label + ": exact facts root keys")
        self.check(facts.get("schema") == FACTS_SCHEMA, label + ": facts schema")
        self.check(facts.get("adapterId") == "deepseek-v41",
                   label + ": facts adapterId")
        self.check(isinstance(facts.get("modelName"), str) and facts["modelName"],
                   label + ": facts modelName")
        self.check(isinstance(facts.get("revision"), str) and facts["revision"],
                   label + ": facts revision")
        layer_count = facts.get("layerCount")
        layers = facts.get("layers")
        self.check(isinstance(layer_count, int) and layer_count > 0,
                   label + ": layerCount")
        self.check(isinstance(layers, list) and len(layers) == layer_count,
                   label + ": layer table length")
        self.check(isinstance(facts.get("hiddenSize"), int) and facts["hiddenSize"] > 0,
                   label + ": hiddenSize")
        for field in ("nonModelInputMaxBytes", "nonModelInputMaxTensors"):
            self.check(isinstance(facts.get(field), int) and facts[field] > 0,
                       label + ": " + field)
        self.check_generation(facts.get("generation", {}))
        engram = facts.get("engram", {})
        self.check(isinstance(engram, dict) and set(engram) == {"layers", "layout"},
                   label + ": engram field set")
        self.check(isinstance(engram.get("layout"), str) and engram["layout"],
                   label + ": engram layout")

        known_dtypes = {"float32", "float16", "bfloat16", "int64", "int32",
                        "uint8", "int8"}
        node_owners = set()
        state_names = set()
        engram_layers = []
        previous_cut = 0
        per_layer_seen = []
        for entry in layers or []:
            prefix = label + ".layers[%s]" % entry.get("index")
            self.check(set(entry) == FACT_LAYER_KEYS, prefix + ": exact field set")
            index = entry.get("index")
            self.check(index == len(per_layer_seen),
                       prefix + ": layer index in order")
            per_layer_seen.append(index)
            attention = entry.get("attention")
            compression = entry.get("compression")
            self.check(attention in {"SWA", "FULL", "REUSE", "REINDEX"},
                       prefix + ": attention mode")
            self.check(compression in {"none", "ratio1", "ratio2"},
                       prefix + ": compression mode")
            self.check(isinstance(entry.get("engram"), bool), prefix + ": engram bool")
            nodes = entry.get("nodes")
            self.check(isinstance(nodes, list) and nodes, prefix + ": nodes")
            for node in nodes or []:
                self.check(isinstance(node, str) and node and node not in node_owners,
                           prefix + ": unique non-empty node id")
                node_owners.add(node)
                marker = "/onnx/" in node
                head = node.split("/")[0]
                self.check(head.startswith("layer-"), prefix + ": node layer prefix")
                self.check(("layer-%s" % index) == head or
                           node == "layer-%s" % index or marker,
                           prefix + ": node belongs to the declared layer")
            if entry.get("engram"):
                engram_layers.append(index)
            for field in ("kvProducer", "indexKProducer", "candidateMaskProducer"):
                value = entry.get(field)
                self.check(value is None or (isinstance(value, int) and
                                             not isinstance(value, bool)),
                           prefix + ": " + field + " null or int")
            for field in ("indexSource", "candidateSource", "candidateConsumer"):
                self.check(isinstance(entry.get(field), bool),
                           prefix + ": " + field + " bool")
            slots = entry.get("stateSlots")
            self.check(isinstance(slots, list) and slots, prefix + ": state slots")
            has_window = has_count = has_compressed = has_prefix = False
            for slot in slots or []:
                slot_prefix = prefix + ".stateSlots"
                self.check(set(slot) in (FACT_SLOT_KEYS,
                                         FACT_SLOT_KEYS | {FACT_SLOT_INIT_KEY}),
                           slot_prefix + ": field set")
                name = slot.get("name")
                self.check(isinstance(name, str) and name and name not in state_names,
                           slot_prefix + ": unique non-empty name")
                state_names.add(name)
                self.check(slot.get("dtype") in known_dtypes,
                           slot_prefix + ": known dtype")
                shape = slot.get("shape")
                self.check(isinstance(shape, list) and shape and
                           all(isinstance(value, int) and value > 0
                               for value in shape), slot_prefix + ": positive shape")
                if FACT_SLOT_INIT_KEY in slot:
                    init = slot[FACT_SLOT_INIT_KEY]
                    slot_dtype = slot.get("dtype")
                    self.check(isinstance(init, dict), slot_prefix + ": init object")
                    init_kind = init.get("kind") if isinstance(init, dict) else None
                    if init_kind == "value":
                        self.check(set(init) == {"kind", "value"} and
                                   isinstance(init.get("value"), int) and
                                   not isinstance(init.get("value"), bool) and
                                   slot_dtype in INTEGER_DTYPES,
                                   slot_prefix + ": declared integer init")
                    elif init_kind == "neg_inf":
                        self.check(set(init) == {"kind"} and
                                   slot_dtype in FLOATING_DTYPES,
                                   slot_prefix + ": declared negative-infinity init")
                    else:
                        # The historical canonical form omits the all-zero
                        # default; any other declared kind is unknown.
                        self.check(False, slot_prefix + ": known declared init kind")
                region = slot.get("validRegion", {})
                self.check(set(region) == FACT_REGION_KEYS,
                           slot_prefix + ": validRegion field set")
                kind = region.get("kind")
                capacity = region.get("capacity")
                ratio = region.get("ratio")
                if kind == "window":
                    has_window = True
                    self.check(isinstance(capacity, int) and capacity > 0 and ratio == 0,
                               slot_prefix + ": window region rule")
                    self.check(isinstance(shape, list) and len(shape) >= 2 and
                               shape[1] == capacity, slot_prefix + ": window capacity")
                elif kind == "count":
                    has_count = True
                    self.check(capacity == 1 and ratio == 0 and shape == [1],
                               slot_prefix + ": count region rule")
                elif kind == "compressed-group":
                    has_compressed = True
                    expected = 2 if compression == "ratio2" else (
                        1 if compression == "ratio1" else None)
                    self.check(capacity == 0 and ratio == expected,
                               slot_prefix + ": compressed region rule")
                elif kind == "prefix-tail":
                    has_prefix = True
                    self.check(isinstance(capacity, int) and capacity > 1 and ratio == 0,
                               slot_prefix + ": prefix-tail region rule")
                    self.check(len(shape) == 2 and shape[1] + 1 >= capacity and
                               shape[1] <= capacity, slot_prefix + ": tail extent")
                else:
                    self.check(False, slot_prefix + ": known validRegion kind")
            self.check(has_window, prefix + ": window slot present")
            if attention == "SWA":
                self.check(compression == "none" and entry.get("kvProducer") is None and
                           entry.get("indexKProducer") is None and
                           entry.get("candidateMaskProducer") is None,
                           prefix + ": SWA declares no compression producer")
                self.check(not entry.get("indexSource") and
                           not entry.get("candidateSource") and
                           not entry.get("candidateConsumer"),
                           prefix + ": SWA declares no CSA2 source")
                self.check(not has_compressed, prefix + ": SWA has no compressed state")
            if attention in ("REUSE", "REINDEX"):
                owner = None
                for earlier in reversed(layers[:index]):
                    if (earlier.get("attention") == "FULL" and
                            earlier.get("compression") == compression):
                        owner = earlier["index"]
                        break
                self.check(entry.get("kvProducer") == owner and
                           entry.get("indexKProducer") == owner,
                           prefix + ": names the compression-group owner")
            if attention == "FULL":
                self.check(entry.get("kvProducer") == index and
                           entry.get("indexKProducer") == index,
                           prefix + ": FULL owns its buffers")
                self.check(bool(entry.get("indexSource")),
                           prefix + ": FULL sources index K")
                self.check(not entry.get("candidateConsumer"),
                           prefix + ": FULL does not consume its own mask")
                self.check(has_compressed, prefix + ": FULL has compressed state")
            if attention == "REINDEX":
                self.check(bool(entry.get("indexSource")),
                           prefix + ": REINDEX recomputes top-k")
            if attention == "REUSE":
                self.check(not entry.get("indexSource"),
                           prefix + ": REUSE reuses the group's index K")
            produced_mask = entry.get("candidateMaskProducer") == index
            consumed_mask = (entry.get("candidateMaskProducer") is not None and
                             entry.get("candidateMaskProducer") != index)
            self.check(entry.get("candidateSource") == produced_mask,
                       prefix + ": candidateSource agrees with producer")
            self.check(entry.get("candidateConsumer") == consumed_mask,
                       prefix + ": candidateConsumer agrees with producer")
            if entry.get("candidateMaskProducer") is not None:
                producer = entry["candidateMaskProducer"]
                self.check(0 <= producer <= index, prefix + ": mask producer not future")
                self.check(bool(layers[producer].get("candidateSource")),
                           prefix + ": mask producer is a source")
            if attention in ("SWA", "FULL"):
                self.check(has_count, prefix + ": owned count state")
        self.check(engram_layers == list(engram.get("layers", [])),
                   label + ": Engram layer list agrees with the layer table")
        cuts = facts.get("legalWholeLayerCuts")
        self.check(isinstance(cuts, list) and cuts, label + ": legal cuts")
        for cut in cuts or []:
            self.check(isinstance(cut, int) and 0 < cut < layer_count,
                       label + ": cut in range")
            self.check(cut > previous_cut, label + ": cuts strictly increasing")
            previous_cut = cut
            conflict = self.dependency_conflict(layers, cut)
            self.check(not conflict, label + ": cut %d dependency safe" % cut)
            starts = layers[cut]["attention"] == "FULL" or all(
                layer["attention"] == "SWA" for layer in layers[cut:])
            self.check(starts, label + ": cut begins a FULL/terminal-SWA horizon")
        # canonical digest claimed by the splitter is recomputed by the catalog
        # check.
        return facts

    @staticmethod
    def dependency_conflict(layers, cut: int) -> str:
        parts = []
        named_compression = set()
        named_mask = set()
        index_k_conflict = False
        index_k_owner = 0
        for layer in layers[cut:]:
            producer = layer.get("kvProducer")
            if producer is not None and producer < cut and producer not in named_compression:
                named_compression.add(producer)
                parts.append("splits the compression group owned by layer %d" % producer)
            producer = layer.get("indexKProducer")
            if (producer is not None and producer < cut and not index_k_conflict and
                    (layer.get("kvProducer") != producer)):
                index_k_conflict = True
                index_k_owner = producer
            producer = layer.get("candidateMaskProducer")
            if producer is not None and producer < cut and producer not in named_mask:
                named_mask.add(producer)
                parts.append("splits the candidate mask dependency on layer %d" % producer)
        if index_k_conflict:
            parts.append("splits the index K dependency on layer %d" % index_k_owner)
        return " and ".join(parts)

    # -- descriptor / recipe ----------------------------------------------
    def check_model(self, model, label: str) -> None:
        self.check(isinstance(model, dict), label + ": model object")
        self.check(set(model) == MODEL_KEYS, label + ": exact descriptor keys")
        adapter = model.get("adapter", {})
        self.check(isinstance(adapter, dict) and set(adapter) == ADAPTER_KEYS,
                   label + ": adapter descriptor keys")
        self.check(adapter.get("name") == "deepseek-v41",
                   label + ": adapter name")
        self.check(model.get("model_format") in adapter.get("model_formats", []),
                   label + ": model format accepted by adapter")
        self.check(model.get("precision") in adapter.get("precisions", []),
                   label + ": precision accepted by adapter")
        self.check(adapter.get("version"), label + ": adapter version")
        self.check(isinstance(adapter.get("backends"), list) and adapter["backends"],
                   label + ": adapter backends")
        for field in ADAPTER_KEYS:
            if field.endswith("_digest"):
                self.check(self.is_digest(adapter.get(field)),
                           label + ": adapter " + field)
        for field in ("content_digest", "semantics_digest", "graph_digest"):
            self.check(self.is_digest(model.get(field)), label + ": " + field)
        self.check(model.get("source_revision"), label + ": source revision")

    def check_recipe(self, recipe, label: str) -> None:
        self.check(isinstance(recipe, dict), label + ": recipe object")
        self.check(set(recipe) == RECIPE_KEYS, label + ": exact recipe keys")
        for field in ("artifact_profile_digest", "assembler_descriptor_digest"):
            self.check(self.is_digest(recipe.get(field)), label + ": " + field)
        for field in ("max_source_bytes", "max_assembled_bytes", "max_nodes"):
            self.check(isinstance(recipe.get(field), int) and recipe[field] > 0,
                       label + ": " + field)
        for field in ("backend_abi", "precision", "quantization", "layout",
                      "padding", "protection_epoch"):
            self.check(isinstance(recipe.get(field), str) and recipe[field],
                       label + ": " + field)

    # -- graph -------------------------------------------------------------
    def check_graph(self, catalog, facts, label: str):
        source = catalog["source"]
        source_path = self.generated / source["file"]
        source_bytes = source_path.read_bytes()
        self.check(self.file_digest(source_path) == source.get("digest"),
                   label + ": source file digest")
        self.check(source.get("bytes") == len(source_bytes),
                   label + ": source byte count")
        # Recompute the canonical ONNX identity from the committed bytes.  The
        # identity implementation reproduces the maintained spec182 identity
        # vectors and is the parity partner of the native graphFactsJson.
        identity = exporter.canonical_onnx_identity(source_path)
        self.check(identity["graph_digest"] == source["canonical_graph_digest"],
                   label + ": canonical graph identity recomputed")
        self.check(identity["initializer_digest"] ==
                   self.index["source"]["canonical_initializer_digest"],
                   label + ": canonical initializer identity recomputed")
        # Both layouts share one canonical source, kept inline so the native
        # reader derives the initializer content identity from the graph bytes
        # and no second initializer object is pinned.
        self.check("initializer_file" not in source and
                   "initializer_bytes" not in source and
                   "initializer_digest" not in source,
                   label + ": the shared canonical source declares no initializer object")
        model = onnx.load(str(source_path), load_external_data=False)
        self.check(all(tensor.data_location != TensorProto.EXTERNAL
                       for tensor in model.graph.initializer),
                   label + ": canonical source has no external initializers")

        graph = model.graph
        nodes = list(graph.node)
        ordinal_count = len(nodes)
        mapping = catalog["node_mapping"]
        self.check(isinstance(mapping, dict), label + ": node_mapping object")
        seen = {}
        semantic_layer_by_ordinal = {}
        for node_id, ordinals in mapping.items():
            self.check(isinstance(ordinals, list) and ordinals,
                       label + ": mapping ordinals for " + node_id)
            head = node_id.split("/")[0]
            self.check(head.startswith("layer-") and head[6:].isdigit(),
                       label + ": node id layer prefix " + node_id)
            layer = int(head[6:])
            for ordinal in ordinals or []:
                self.check(isinstance(ordinal, int) and 0 <= ordinal < ordinal_count,
                           label + ": ordinal in range for " + node_id)
                self.check(ordinal not in seen,
                           label + ": ordinal %s mapped once" % ordinal)
                seen[ordinal] = node_id
                semantic_layer_by_ordinal[ordinal] = layer
            self.check(list(ordinals) == sorted(ordinals),
                       label + ": ordinals sorted for " + node_id)
        self.check(len(seen) == ordinal_count,
                   label + ": node_mapping covers %d/%d ordinals" %
                   (len(seen), ordinal_count))
        self.check(set(seen) == set(range(ordinal_count)),
                   label + ": node_mapping covers 0..N-1 exactly once")
        fact_nodes = set()
        per_layer = []
        for layer in facts["layers"]:
            ids = layer["nodes"]
            per_layer.append(len(ids))
            for node_id in ids:
                self.check(node_id in mapping, label + ": facts node " + node_id)
                fact_nodes.add(node_id)
        self.check(fact_nodes == set(mapping),
                   label + ": facts nodes equal node_mapping keys")
        self.check(sum(per_layer) == ordinal_count,
                   label + ": per-layer node counts sum to the graph")
        self.check(per_layer == self.index["source"]["node_count_per_layer"],
                   label + ": per-layer node counts are the committed canonical ones")
        self.notes.append(label + ": nodes=%d per-layer=%s" %
                          (ordinal_count, per_layer))

        # Tensor edges: every tensor the mapped nodes use is resolvable and the
        # semantic owner of a producer is never later than its consumer.
        producers = {}
        for index, node in enumerate(nodes):
            for output in node.output:
                if output:
                    producers.setdefault(output, index)
        inputs = {value.name for value in graph.input}
        known_tensors = set(inputs) | {initializer.name for initializer in graph.initializer}
        semantic_index = {ordinal: position for position, ordinal in
                          enumerate(sorted(seen))}
        semantic_index_of = {ordinal: semantic_index[ordinal]
                             for ordinal in seen}
        tail_identity = {}
        graph_outputs = {value.name for value in graph.output}
        edges_crossing = {}
        for index, node in enumerate(nodes):
            self.check(node.op_type, label + ": node %d has an op type" % index)
            for name in node.input:
                self.check(name == "" or name in known_tensors or name in producers,
                           label + ": node %d input resolvable" % index)
                if name in producers:
                    self.check(semantic_index_of[producers[name]] <=
                               semantic_index_of[index],
                               label + ": edge %s runs forward" % name)
                    producer_layer = semantic_layer_by_ordinal[producers[name]]
                    consumer_layer = semantic_layer_by_ordinal[index]
                    if producer_layer != consumer_layer:
                        edges_crossing.setdefault(name, set()).add(
                            (producer_layer, consumer_layer))
            for name in node.output:
                if name:
                    known_tensors.add(name)
            if node.op_type == "Identity" and len(node.output) == 1 and \
                    node.output[0] in graph_outputs:
                tail_identity[index] = node.output[0]

        # Tail output owners must agree with the canonical tensor-name
        # convention (layer / diag / shared Engram tail / epoch handoff /
        # logits); the one canonical graph is shared by both layouts, so the
        # convention is layout-independent.
        for ordinal, output in tail_identity.items():
            layer = semantic_layer_by_ordinal[ordinal]
            owner = self.tail_output_owner(output)
            self.check(owner == layer,
                       label + ": tail output %s owned by layer %s, mapped %s" %
                       (output, owner, layer))

        # Layout rules over the same ownership: FULL is one role over every
        # layer with no cut/handoff; PP is the two role intervals split at the
        # one legal whole-layer cut.
        splitter = catalog["splitter"]
        roles = splitter["roles"]
        full_layout = len(roles) == 1
        self.check(len(roles) in (1, 2), label + ": one or two roles")
        if full_layout:
            self.check(splitter.get("kind") == "DEEPSEEK_V41",
                       label + ": splitter kind")
            self.check("layer_cut" not in splitter,
                       label + ": FULL layout declares no layer_cut")
            self.check(splitter.get("boundary_outputs") == [],
                       label + ": FULL layout has no handoff")
            self.check(splitter.get("input_ingress_role") == roles[0] and
                       splitter.get("result_egress_role") == roles[0],
                       label + ": FULL ingress/egress is the only role")
            self.check(set(splitter) == FULL_SPLITTER_KEYS,
                       label + ": FULL splitter keys")
            lowered = roles[0].lower()
            self.check("stage" in lowered or "pipeline" in lowered,
                       label + ": FULL role name keeps the whole-layer convention")
            role_of_layer = lambda layer: roles[0]
        else:
            self.check(splitter.get("kind") == "DEEPSEEK_V41",
                       label + ": splitter kind")
            self.check(set(splitter) == PP_SPLITTER_KEYS,
                       label + ": PP splitter keys")
            self.check(roles[0] != roles[1], label + ": distinct PP roles")
            cut = splitter.get("layer_cut")
            self.check(isinstance(cut, int) and 0 < cut < facts["layerCount"],
                       label + ": PP cut in range")
            self.check(cut in facts["legalWholeLayerCuts"],
                       label + ": PP cut is a declared legal cut")
            self.check(not self.dependency_conflict(facts["layers"], cut),
                       label + ": PP cut dependency safe")
            self.check(splitter.get("input_ingress_role") == roles[0] and
                       splitter.get("result_egress_role") == roles[1],
                       label + ": PP ingress/egress order")
            role_of_layer = lambda layer: roles[0] if layer < cut else roles[1]
        self.check(splitter.get("facts_digest") == self.canonical_digest(facts),
                   label + ": splitter facts_digest matches canonical facts")
        for field in ("artifact_digests_by_role", "fragment_digests_by_role",
                      "resources_by_role"):
            entries = splitter.get(field, {})
            self.check(isinstance(entries, dict) and set(entries) == set(roles),
                       label + ": " + field + " covers the roles")
        for role in roles:
            digests = splitter["artifact_digests_by_role"].get(role)
            self.check(isinstance(digests, list) and digests and
                       all(self.is_digest(value) for value in digests),
                       label + ": artifact digests for " + role)
            self.check(self.is_digest(splitter["fragment_digests_by_role"].get(role)),
                       label + ": fragment digest for " + role)
            resources = splitter["resources_by_role"].get(role, {})
            self.check(isinstance(resources, dict) and set(resources) == RESOURCE_KEYS,
                       label + ": resource profile keys for " + role)
            self.check(isinstance(resources.get("backends"), list) and
                       resources["backends"], label + ": role backends")
            self.check(all(isinstance(resources.get(field), int) and
                           resources[field] >= 0 for field in
                           ("weight_bytes", "workspace_bytes", "kv_bytes",
                            "activation_bytes", "transient_bytes")),
                       label + ": role byte budgets")
            self.check(isinstance(resources.get("safety_margin"), (int, float)) and
                       resources["safety_margin"] >= 1.0,
                       label + ": role safety margin")

        # Boundary = exactly the role-crossing tensors of the one canonical
        # source graph.
        boundary = splitter.get("boundary_outputs") or []
        self.check(len(boundary) == len(set(boundary)),
                   label + ": boundary tensors unique")
        crossing = set()
        for name, layers in edges_crossing.items():
            for producer_layer, consumer_layer in layers:
                producer_role = role_of_layer(producer_layer)
                consumer_role = role_of_layer(consumer_layer)
                if producer_role == consumer_role:
                    continue
                self.check(producer_role == roles[0] and consumer_role == roles[1],
                           label + ": tensor %s crosses forward" % name)
                crossing.add(name)
        self.check(crossing == set(boundary),
                   label + ": boundary_outputs is exactly the crossing set %s" %
                   sorted(crossing))
        self.notes.append(label + ": roles=%s cut=%s boundary=%s" %
                          (roles, splitter.get("layer_cut"), boundary))

        # State table: every facts slot bound to the canonical physical tensor
        # of its layer interval with the declared dtype/shape; roles exactly
        # cover the splitter roles.
        state_inputs = catalog["state_inputs"]
        state_outputs = catalog["state_outputs"]
        self.check(isinstance(state_inputs, dict) and
                   set(state_inputs) == set(roles),
                   label + ": state_inputs roles")
        self.check(isinstance(state_outputs, dict) and
                   set(state_outputs) == set(roles),
                   label + ": state_outputs roles")
        graph_input_info = {value.name: value for value in graph.input}
        graph_output_info = {value.name: value for value in graph.output}
        graph_output_producer = {}
        for index, node in enumerate(nodes):
            for output in node.output:
                if output:
                    graph_output_producer[output] = index

        def tensor_contract(value_info):
            if value_info.type.HasField("tensor_type"):
                tensor_type = value_info.type.tensor_type
                dtype = ONNX_DTYPES.get(tensor_type.elem_type, "unknown")
                shape = []
                if tensor_type.HasField("shape"):
                    for dimension in tensor_type.shape.dim:
                        if dimension.HasField("dim_value"):
                            shape.append(int(dimension.dim_value))
                        elif dimension.HasField("dim_param"):
                            shape.append(dimension.dim_param)
                        else:
                            shape.append(None)
                return dtype, shape
            return "unknown", []

        slots_checked = 0
        bound_semantics = {}
        for layer in facts["layers"]:
            role = role_of_layer(layer["index"])
            for slot in layer["stateSlots"]:
                name = slot["name"]
                inputs = state_inputs[role].get(name)
                outputs = state_outputs[role].get(name)
                self.check(isinstance(inputs, list) and len(inputs) == 1,
                           label + ": slot %s input binding" % name)
                self.check(isinstance(outputs, list) and len(outputs) == 1,
                           label + ": slot %s output binding" % name)
                if not inputs or not outputs:
                    continue
                physical_input, physical_output = inputs[0], outputs[0]
                expected_input, expected_output = exporter.physical_state_name(name)
                self.check(physical_input == expected_input and
                           physical_output == expected_output,
                           label + ": slot %s binds the canonical physical tensor" % name)
                self.check(physical_input in graph_input_info,
                           label + ": slot %s physical input in graph" % name)
                self.check(physical_output in graph_output_info,
                           label + ": slot %s physical output is a graph output" % name)
                self.check(physical_output in graph_output_producer,
                           label + ": slot %s physical output has a producer" % name)
                self.check(physical_input != physical_output,
                           label + ": slot %s distinct input/output" % name)
                for port, value_info in ((physical_input, graph_input_info.get(physical_input)),
                                         (physical_output,
                                          graph_output_info.get(physical_output))):
                    if value_info is None:
                        continue
                    dtype, shape = tensor_contract(value_info)
                    self.check(dtype == slot["dtype"],
                               label + ": slot %s dtype %s == %s" %
                               (name, dtype, slot["dtype"]))
                    self.check(shape == slot["shape"],
                               label + ": slot %s shape %s == %s" %
                               (name, shape, slot["shape"]))
                region = slot["validRegion"]
                if region["kind"] == "window":
                    self.check(slot["shape"][1] == region["capacity"],
                               label + ": slot %s window rows" % name)
                elif region["kind"] == "count":
                    self.check(slot["shape"] == [1],
                               label + ": slot %s cursor shape" % name)
                elif region["kind"] == "compressed-group":
                    self.check(slot["shape"][1] >= region["ratio"],
                               label + ": slot %s compressed rows" % name)
                bound_semantics[name] = (physical_input, physical_output, role)
                slots_checked += 1
        self.notes.append(label + ": state slots checked=%d" % slots_checked)

        # Cross-links between catalog sections.  Source, graph and manifest
        # identity are shared by both layouts; the sealed asset manifest is the
        # model manifest both catalogs commit to.
        self.check(catalog["model"]["graph_digest"] ==
                   source["canonical_graph_digest"],
                   label + ": descriptor graph digest == source graph digest")
        self.check(catalog["model"]["model_name"] == facts["modelName"],
                   label + ": descriptor model name == facts model name")
        self.check(source["model_manifest_digest"] ==
                   catalog["publication"]["package_manifest_digest"],
                   label + ": publication package digest == model manifest")
        asset_manifest_path = self.generated / "asset-manifest.json"
        self.require(asset_manifest_path.is_file(),
                     label + ": missing sealed asset manifest")
        self.check(self.file_digest(asset_manifest_path) ==
                   source["model_manifest_digest"],
                   label + ": sealed asset manifest is the shared model manifest")
        asset_manifest = json.loads(asset_manifest_path.read_text())
        self.check(asset_manifest.get("schema") == "ndnsf-model-assets-v1" and
                   asset_manifest.get("state") == "SEALED",
                   label + ": sealed asset manifest schema")
        files = asset_manifest.get("files", {})
        self.check(files.get("canonicalGraph", {}).get("path") == source["file"] and
                   files["canonicalGraph"].get("sha256") ==
                   source["digest"][len("sha256:"):],
                   label + ": asset package canonical graph commitment")
        initializer_file = self.index["source"]["initializer_file"]
        self.check(files.get("canonicalWeights", {}).get("path") ==
                   initializer_file and
                   files["canonicalWeights"].get("sha256") ==
                   self.index["source"]["initializer_digest"][len("sha256:"):],
                   label + ": asset package canonical weights commitment")
        self.check("tokenizer" in files, label + ": asset package tokenizer")
        self.check(catalog.get("schema") == CATALOG_SCHEMA,
                   label + ": catalog schema")
        self.check(catalog.get("input_format") in ("JSON", "OPAQUE"),
                   label + ": input_format")
        self.check(isinstance(catalog.get("max_payload_bytes"), int) and
                   catalog["max_payload_bytes"] > 0,
                   label + ": max_payload_bytes")
        self.check_recipe(catalog["recipe"], label + ".recipe")
        for field in ("artifact_root",):
            self.check(isinstance(catalog["publication"].get(field), str) and
                       catalog["publication"][field],
                       label + ": publication." + field)
        self.check(isinstance(catalog["publication"].get("max_publication_bytes"), int),
                   label + ": publication.max_publication_bytes")
        self.check(catalog["publication"].get("package_manifest_digest") ==
                   catalog["source"]["model_manifest_digest"],
                   label + ": publication package digest")
        self.check(catalog["publication"].get("material_bundle_policy") ==
                   "prepared-role-v1", label + ": material bundle policy")
        self.check(catalog["recipe"]["precision"] == catalog["model"]["precision"],
                   label + ": recipe precision")
        self.check(catalog["recipe"]["quantization"] ==
                   catalog["model"].get("quantization_subtype", "none"),
                   label + ": recipe quantization")
        self.check(len(catalog["source"]["data_name"]) > 1 and
                   catalog["source"]["data_name"].startswith("/"),
                   label + ": source data name")
        return {
            "nodes": ordinal_count,
            "per_layer": per_layer,
            "slots": slots_checked,
            "roles": roles,
            "cut": splitter.get("layer_cut"),
            "boundary": boundary,
            "source": source,
            "state_bindings": bound_semantics,
        }

    @staticmethod
    def tail_output_owner(name: str) -> int:
        """Owning layer of a canonical-source graph output from its name."""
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
        if name.endswith("engram_tail.next"):
            return ENGRAM_LAYERS[0]
        if "epoch_output." in name or "epoch_input." in name:
            return CANONICAL_CUT - 1
        if name.endswith("logits"):
            return LAYER_COUNT - 1
        raise CheckFailure("tail output '" + name + "' has no layer in its name")

    # -- layouts -----------------------------------------------------------
    def check_layout(self, layout: str, index: dict) -> dict:
        path = self.generated / ("catalog-" + layout + ".json")
        label = layout
        self.require(path.is_file(), "missing catalog " + str(path))
        catalog = json.loads(path.read_text(encoding="utf-8"))
        failures_before = len(self.failures)
        self.check(isinstance(catalog, dict), label + ": catalog parses")
        for field in ("schema", "model", "source", "recipe", "publication",
                      "input_format", "max_payload_bytes", "splitter",
                      "deepseek_v41", "node_mapping", "state_inputs",
                      "state_outputs"):
            self.check(field in catalog, label + ": catalog field " + field)
        if len(self.failures) != failures_before:
            raise CheckFailure(label + ": catalog is missing required fields")
        self.check(catalog["schema"] == CATALOG_SCHEMA, label + ": catalog schema")
        self.check_model(catalog["model"], label + ".model")
        source_fields = set(catalog["source"])
        self.check(source_fields == SOURCE_KEYS | {"file", "bytes"},
                   label + ": source fields")
        facts = self.check_facts(catalog["deepseek_v41"], label + ".facts")
        result = self.check_graph(catalog, facts, label)
        self.check(result["source"]["canonical_graph_digest"] ==
                   catalog["model"]["graph_digest"],
                   label + ": canonical ONNX graph identity")
        sidecar = index["layouts"][layout]
        self.check(sidecar.get("facts_digest") ==
                   catalog["splitter"]["facts_digest"],
                   label + ": sidecar facts digest")
        return {"catalog": catalog,
                "initializer_file": index["source"]["initializer_file"],
                "initializer_digest": index["source"]["initializer_digest"],
                **result}

    # -- profiles / asset package -----------------------------------------
    def check_profile(self, layout: str, info: dict) -> None:
        path = self.generated / ("local-profile-" + layout + ".json")
        label = "profile-" + layout
        self.require(path.is_file(), "missing local profile " + str(path))
        profile = json.loads(path.read_text(encoding="utf-8"))
        self.check(profile.get("schema") == PROFILE_SCHEMA,
                   label + ": profile schema")
        self.check(profile.get("canonicalGraphIdentity") ==
                   self.index["source"]["canonical_graph_digest"],
                   label + ": profile canonicalGraphIdentity is the shared source graph")
        model = profile.get("model", {})
        catalog_model = info["catalog"]["model"]
        self.check(model.get("repository") == catalog_model["model_name"],
                   label + ": profile model.repository")
        self.check(model.get("revision") == catalog_model["source_revision"],
                   label + ": profile model.revision")
        self.check(model.get("precision") == catalog_model["precision"],
                   label + ": profile model.precision")
        self.check(model.get("quantization") ==
                   catalog_model.get("quantization_subtype", "none"),
                   label + ": profile model.quantization")
        for field in ("name", "family"):
            self.check(isinstance(model.get(field), str) and model[field],
                       label + ": profile model." + field)
        for field in LOCAL_BUDGET_FIELDS:
            value = profile.get("budgets", {}).get(field)
            self.check(isinstance(value, int) and not isinstance(value, bool) and
                       value > 0, label + ": budget " + field)
        self.check(isinstance(profile.get("requestIdentities"), dict) and
                   set(profile["requestIdentities"]) ==
                   {"taskDescriptor", "adapterComposition", "inputLayout"},
                   label + ": requestIdentities")
        for field, value in profile.get("requestIdentities", {}).items():
            self.check(self.is_digest(value), label + ": requestIdentities." + field)
        platform = profile.get("platform")
        self.check(isinstance(platform, dict) and
                   platform.get("kind") in ("host", "minindn"),
                   label + ": platform")
        roles = info["roles"]
        providers = profile.get("providers")
        self.check(isinstance(providers, list) and 1 <= len(providers) <= 2,
                   label + ": providers")
        covered = [role for row in providers or [] for role in row.get("roles", [])]
        self.check(sorted(covered) == sorted(roles) and
                   len(set(covered)) == len(covered),
                   label + ": providers cover the catalog roles exactly once")
        if platform.get("kind") == "host":
            nodes = {row.get("node", "local") for row in providers or []}
            self.check(nodes == {"local"}, label + ": host providers share node local")
        capture_rows = profile.get("providerCapture")
        if capture_rows is not None:
            self.check(isinstance(capture_rows, dict) and capture_rows and
                       set(capture_rows) <= {"provider-" + str(index)
                                             for index in range(len(providers))},
                       label + ": providerCapture cover")
            for provider_id, capture in capture_rows.items():
                self.check(isinstance(capture, dict) and
                           capture.get("capture-complete-kv-state") is True and
                           isinstance(capture.get("capture-logits-output"), list) and
                           capture["capture-logits-output"] and
                           all(isinstance(name, str) and name and
                               name.isascii() and len(name.encode()) <= 1024
                               for name in capture["capture-logits-output"]) and
                           len(set(capture["capture-logits-output"])) ==
                           len(capture["capture-logits-output"]) and
                           isinstance(capture.get("capture-max-request-bytes"), int) and
                           not isinstance(capture.get("capture-max-request-bytes"), bool) and
                           0 < capture["capture-max-request-bytes"] <= 4 * 1024 ** 3,
                           label + ": providerCapture " + provider_id)
                graph_outputs = {value.name for value in
                                 onnx.load(str(self.generated /
                                               info["source"]["file"]),
                                           load_external_data=False).graph.output}
                crossing = set(self.index["source"]["boundary_outputs"])
                for name in capture["capture-logits-output"]:
                    # A named capture is either a canonical graph output or a
                    # sealed crossing tensor the role preparer exposes.
                    if name in graph_outputs:
                        continue
                    self.check(name in crossing and name in info["boundary"],
                               label + ": providerCapture output " + name +
                               " is a canonical output or sealed crossing tensor")
        fixture = profile.get("fixture", {})
        turns = fixture.get("turns")
        self.check(isinstance(turns, list) and len(turns) == 2,
                   label + ": two frozen turns")
        self.check(fixture.get("tensor_name") == TOKEN_INPUT,
                   label + ": tensor_name")
        options = json.loads((self.generated / "generation-options.json").read_text())
        for turn_index, turn in enumerate(turns or []):
            tokens = turn.get("input_tokens")
            self.check(isinstance(tokens, list) and tokens and
                       all(isinstance(value, int) and 0 <= value < 64
                           for value in tokens),
                       label + ": turn %d tokens" % turn_index)
            generation = dict(options)
            generation.update(turn.get("generation", {}))
            self.check(generation.get("useCache") is True and
                       generation.get("outputMode") == "TOKEN_STREAMING",
                       label + ": turn %d streaming options" % turn_index)
            max_new = generation.get("maxNewTokens")
            self.check(isinstance(max_new, int) and max_new > 0 and
                       len(tokens) + max_new <= MAX_CONTEXT_TOKENS,
                       label + ": turn %d generation budget" % turn_index)
            self.check(generation.get("tokenInputName") ==
                       info["catalog"]["deepseek_v41"]["generation"]["tokenInputName"],
                       label + ": turn %d token input name" % turn_index)
            generation_id = turn.get("generation", {}).get("generationId")
            self.check(isinstance(generation_id, str) and
                       len(generation_id) == 32 and
                       all(character in "0123456789abcdef"
                           for character in generation_id),
                       label + ": turn %d generation id" % turn_index)
        prompts = [turn.get("input_tokens") for turn in turns or []]
        self.check(prompts == [PROMPT_TOKENS, SHORT_PROMPT_TOKENS],
                   label + ": frozen prompt token sequences")
        self.check([turn.get("generation", {}).get("maxNewTokens")
                    for turn in turns or []] == [MAX_NEW_TOKENS["main"],
                                                 MAX_NEW_TOKENS["short"]],
                   label + ": frozen generation budgets")
        expected = fixture.get("expected_committed_prefix")
        self.check(expected == [MAX_NEW_TOKENS["main"], MAX_NEW_TOKENS["short"]],
                   label + ": expected committed prefix")
        # Asset package: the shared recipe/manifest and the per-layout profile
        # commitment must agree, and the sealed manifest must reproduce the
        # recipe exactly.
        manifest_path = self.generated / "asset-manifest.json"
        recipe_path = self.generated / "asset-recipe.json"
        self.require(manifest_path.is_file() and recipe_path.is_file(),
                     label + ": missing asset package")
        manifest = json.loads(manifest_path.read_text())
        recipe = json.loads(recipe_path.read_text())
        self.check(manifest.get("schema") == "ndnsf-model-assets-v1" and
                   manifest.get("state") == "SEALED",
                   label + ": sealed manifest")
        canonical = lambda value: json.dumps(value, sort_keys=True,
                                             separators=(",", ":"))
        self.check(canonical(manifest) == canonical(sealed_manifest(recipe)),
                   label + ": manifest is the sealed recipe")
        self.check(manifest.get("recipeDigest") ==
                   hashlib.sha256(canonical(recipe).encode()).hexdigest(),
                   label + ": recipe digest")
        files = recipe.get("files", {})
        for role, row in files.items():
            self.check(set(row) == {"path", "bytes", "sha256"},
                       label + ": recipe file row " + role)
            target = self.generated / row["path"]
            self.check(target.is_file(), label + ": recipe file exists " + role)
            self.check(target.stat().st_size == row["bytes"] and
                       hashlib.sha256(target.read_bytes()).hexdigest() ==
                       row["sha256"], label + ": recipe file digest " + role)
        self.check(files.get("canonicalGraph", {}).get("path") ==
                   info["source"]["file"],
                   label + ": canonicalGraph is the shared catalog source")
        self.check(files.get("canonicalWeights", {}).get("path") ==
                   info["initializer_file"],
                   label + ": canonicalWeights is the normalized initializer asset")
        self.check("tokenizer" in files, label + ": tokenizer asset")
        # Profile commitments to the three JSON inputs are digest bound.  The
        # asset recipe, manifest and generation options are the one shared
        # package; each layout pins its own catalog.
        for field, name in (("assetRecipe", "asset-recipe.json"),
                            ("catalog", "catalog-" + layout + ".json"),
                            ("generationOptions", "generation-options.json")):
            row = profile.get(field, {})
            target = self.generated / name
            self.check(row.get("path") == name and row.get("bytes") ==
                       target.stat().st_size and
                       row.get("sha256") == hashlib.sha256(
                           target.read_bytes()).hexdigest(),
                       label + ": profile " + field + " commitment")
        self.notes.append(label + ": providers=%s turns=%s maxNew=%s" %
                          (covered, prompts, expected))

    # -- same source / layout receipts -------------------------------------
    def check_same_source(self, results: dict) -> None:
        """C3: both layouts seal over one original graph and initializer set."""
        full = results["full"]
        pipeline = results["pp"]
        full_catalog = full["catalog"]
        pipeline_catalog = pipeline["catalog"]
        full_source = full_catalog["source"]
        pipeline_source = pipeline_catalog["source"]
        source = self.index["source"]
        self.check(full_source["file"] == pipeline_source["file"] == source["file"],
                   "same-source: both layouts read one source file")
        self.check(full_source["digest"] == pipeline_source["digest"] ==
                   source["digest"],
                   "same-source: both layouts pin one source file digest")
        self.check(full["source"]["canonical_graph_digest"] ==
                   pipeline["source"]["canonical_graph_digest"] ==
                   source["canonical_graph_digest"],
                   "same-source: both layouts pin one canonical graph digest")
        # The deployed assembler hands this graph to ONNX Runtime, which rejects
        # a model carrying the same node name twice; the joined source therefore
        # renames every duplicate deterministically (node names are not part of
        # the canonical graph identity).
        source_model = onnx.load(str(self.generated / source["file"]),
                                 load_external_data=False)
        node_names = [node.name for node in source_model.graph.node]
        self.check(len(node_names) == source["node_count"] and
                   all(node_names) and len(node_names) == len(set(node_names)),
                   "same-source: canonical source node names are unique")
        self.check(set(index_source for index_source in
                       source["renamed_duplicate_nodes"]) <= set(node_names),
                   "same-source: renamed duplicate nodes are present")
        self.check(full_catalog["model"]["graph_digest"] ==
                   pipeline_catalog["model"]["graph_digest"] ==
                   source["canonical_graph_digest"],
                   "same-source: one model graph digest")
        self.check(self.index["source"]["canonical_initializer_digest"] ==
                   exporter.canonical_onnx_identity(
                       self.generated / source["file"])["initializer_digest"],
                   "same-source: one canonical initializer content digest")
        self.check(full_source["model_manifest_digest"] ==
                   pipeline_source["model_manifest_digest"] ==
                   self.file_digest(self.generated / "asset-manifest.json"),
                   "same-source: one sealed model manifest digest")
        self.check(full_catalog["model"]["source_revision"] ==
                   pipeline_catalog["model"]["source_revision"],
                   "same-source: one source revision")
        self.check(full_catalog["publication"]["package_manifest_digest"] ==
                   pipeline_catalog["publication"]["package_manifest_digest"],
                   "same-source: one publication package digest")
        self.check(full_catalog["deepseek_v41"] == pipeline_catalog["deepseek_v41"],
                   "same-source: one model facts section")
        self.check(full["boundary"] == [] and
                   pipeline["boundary"] == source["boundary_outputs"],
                   "same-source: the pipeline frontier is the graph's crossing set")
        self.check(pipeline["cut"] == CANONICAL_CUT,
                   "same-source: the pipeline layout cuts the shared graph once")

        # The physical state binding of one semantic slot is the same tensor in
        # both layouts; the FULL role simply owns every slot.
        full_bindings = full["state_bindings"]
        pipeline_bindings = pipeline["state_bindings"]
        self.check(full_bindings == pipeline_bindings or
                   {name: value[:2] for name, value in full_bindings.items()} ==
                   {name: value[:2] for name, value in pipeline_bindings.items()},
                   "same-source: both layouts bind the same canonical state tensors")
        self.check(len(full_bindings) == 19,
                   "same-source: one canonical state layout with 19 slots")
        full_tail = [name for name in full_bindings if name.endswith(".engram_tail")]
        self.check(full_tail == ["layer1.engram_tail"],
                   "same-source: one shared Engram tail owned by layer 1")
        pipeline_roles = pipeline_catalog["splitter"]["roles"]
        self.check(len(pipeline_bindings) == len(full_bindings),
                   "same-source: the two pipeline roles cover every canonical slot")
        self.check({value[2] for value in pipeline_bindings.values()} ==
                   set(pipeline_roles),
                   "same-source: pipeline roles bind every canonical slot")
        for name, binding in pipeline_bindings.items():
            layer = int(name[len("layer"):name.index(".")])
            expected_role = (pipeline_roles[0] if layer < CANONICAL_CUT
                             else pipeline_roles[1])
            self.check(binding[2] == expected_role,
                       "same-source: slot " + name + " binds its layer interval")

        # Independent layout receipts over the shared identity: the prepared
        # candidate/fragment/artifact identities differ per layout while the
        # source, graph, initializer and manifest identities do not.
        self.check(full_catalog["splitter"]["facts_digest"] ==
                   pipeline_catalog["splitter"]["facts_digest"],
                   "layout-receipt: one facts identity")
        self.check(full_catalog["model"]["content_digest"] !=
                   pipeline_catalog["model"]["content_digest"],
                   "layout-receipt: distinct layout content digests")
        self.check(full_catalog["model"]["semantics_digest"] !=
                   pipeline_catalog["model"]["semantics_digest"],
                   "layout-receipt: distinct layout semantics digests")
        full_receipt = self.index["layouts"]["full"]["layout_receipt"]
        pipeline_receipt = self.index["layouts"]["pp"]["layout_receipt"]
        self.check(self.is_digest(full_receipt) and self.is_digest(pipeline_receipt) and
                   full_receipt != pipeline_receipt,
                   "layout-receipt: two distinct sealed layout receipts")
        for role, digests in full_catalog["splitter"][
                "artifact_digests_by_role"].items():
            pipeline_digests = pipeline_catalog["splitter"][
                "artifact_digests_by_role"].get(role)
            if pipeline_digests is None:
                continue
            self.check(digests != pipeline_digests,
                       "layout-receipt: role " + role + " receipts differ per layout")
        self.check(full_catalog["splitter"]["artifact_digests_by_role"][
                       full_catalog["splitter"]["roles"][0]][0] !=
                   pipeline_catalog["splitter"]["artifact_digests_by_role"][
                       pipeline_catalog["splitter"]["roles"][0]][0],
                   "layout-receipt: FULL receipt differs from the pipeline ingress receipt")

        # The generated options (state order and successor map) are one frozen
        # model contract shared by the layouts.
        options = json.loads((self.generated / "generation-options.json").read_text())
        self.check(len(options.get("stateInputNames", [])) == 19 and
                   len(options.get("stateOutputNames", [])) == 19,
                   "same-source: one 19-slot generation state contract")
        self.check(options["stateSuccessorMap"] ==
                   ",".join("%s=%s" % (left, right) for left, right in
                            zip(options["stateInputNames"],
                                options["stateOutputNames"])),
                   "same-source: canonical successor map")
        self.notes.append("same-source: graph=%s initializer=%s manifest=%s" %
                          (source["canonical_graph_digest"],
                           source["canonical_initializer_digest"],
                           self.file_digest(self.generated / "asset-manifest.json")))

    # -- deterministic re-export -------------------------------------------
    def check_reproducible_export(self) -> None:
        import shutil
        import subprocess
        import tempfile
        inputs = ("facts.json", "deepseek_v41_toy_full.onnx",
                  "deepseek_v41_toy_role0.onnx", "deepseek_v41_toy_role1.onnx")
        if "rank_catalog" in self.index:
            inputs += ("reference_expected.json", "reference.npz")
        with tempfile.TemporaryDirectory(prefix="spec272-repro-") as directory:
            root = Path(directory)
            for name in inputs:
                source = self.generated / name
                self.check(source.is_file(), "reproducibility: missing input " + name)
                if not source.is_file():
                    return
                shutil.copyfile(source, root / name)
            result = subprocess.run(
                [sys.executable, str(exporter.HERE / "export_catalog.py"),
                 "--generated", str(root)],
                capture_output=True, text=True)
            self.check(result.returncode == 0,
                       "reproducibility: export_catalog.py exits 0 (" +
                       (result.stderr or result.stdout).strip()[-400:] + ")")
            if result.returncode != 0:
                return
            fresh = json.loads((root / "catalog-files.json").read_text())
            # The optional MiniNDN placement projection is a separately invoked
            # output of the same export; the model/catalog export itself must be
            # byte-identical.
            without_projection = lambda value: {key: item for key, item in value.items()
                                                if key not in ("minindn", "rank_minindn")}
            self.check(without_projection(fresh) ==
                       without_projection(self.index),
                       "reproducibility: re-export sidecar is identical")
            ranked = ("catalog-rank.json", "local-profile-rank.json") \
                if "rank_catalog" in self.index else ()
            if ranked:
                reference_dir = "cpp_reference_rank"
                reference_files = tuple(sorted(path.relative_to(root).as_posix()
                                               for path in (root / reference_dir).rglob("*")
                                               if path.is_file()))
                self.check(bool(reference_files), "reproducibility: ranked reference files")
                ranked += reference_files
            for name in exporter.EXPORTED_FILES + ranked:
                if name == "catalog-files.json":
                    continue  # compared above without the optional projection
                committed = self.generated / name
                regenerated = root / name
                self.check(regenerated.is_file() and committed.is_file() and
                           committed.read_bytes() == regenerated.read_bytes(),
                           "reproducibility: " + name + " is byte-identical")
        self.notes.append("reproducibility: second export is byte-identical")

    # -- independent-reference numeric equivalence -------------------------
    def check_numeric_equivalence(self) -> None:
        """Both layouts from the shared source still match the frozen oracle.

        The canonical source graph is executed as the whole-region FULL artifact
        and its per-layer successors are also compared with the independent
        ``role0``/``role1`` reference artifacts.  This proves the same-source
        export did not change any numeric value or token.
        """
        try:
            import numpy as np
            import onnx
            import onnxruntime as ort
            import tempfile
        except ImportError as error:  # pragma: no cover - fixed fixture env
            self.failures.append("equivalence: missing numeric dependency: " +
                                 str(error))
            return
        reference_path = self.generated / "cpp_reference" / "index.json"
        if not reference_path.is_file():
            self.failures.append(
                "equivalence: missing generated/cpp_reference/index.json; run "
                "check_fixture.py first")
            return
        reference = json.loads(reference_path.read_text())
        facts = json.loads((self.generated / "facts.json").read_text())
        source = self.index["source"]
        model = onnx.load(str(self.generated / source["file"]))
        phases = source.get("parallel_phases", [])
        if phases:
            rank_ports = {name for phase in phases for name in
                          [phase["output"], *(branch["partial"] for branch in phase["ranks"])]}
            typed = {value.name: value for value in model.graph.value_info}
            self.require(rank_ports <= typed.keys(), "equivalence: missing typed rank ports")
            for name in sorted(rank_ports):
                model.graph.output.add().CopyFrom(typed[name])
        # ONNX Runtime rejects duplicate node names; node names are not part of
        # the canonical identity, so the measurement copy names every node.
        for index, node in enumerate(model.graph.node):
            node.name = "canonical_node_%d" % index
        dtype_map = {"float32": np.float32, "int64": np.int64,
                     "bool": np.bool_}
        session_options = ort.SessionOptions()
        session_options.intra_op_num_threads = 1
        session_options.inter_op_num_threads = 1
        session_options.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
        session_options.graph_optimization_level = \
            ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
        atol = reference["atol"]
        rtol = reference["rtol"]

        def read_step(case, artifact, step):
            descriptor = reference["cases"][case]["artifacts"][artifact]["steps"][step]
            payload = (self.generated / "cpp_reference" / descriptor["bin"]).read_bytes()
            tensors = {}
            for row in descriptor["tensors"]:
                tensors[row["graph_output"]] = np.frombuffer(
                    payload, dtype=dtype_map[row["dtype"]], count=row["elements"],
                    offset=row["offset"]).reshape(row["shape"])
            return descriptor, tensors

        def canonical_input(name):
            name = name[:-len(".next")] if name.endswith(".next") else name
            if name.endswith("engram_tail"):
                return exporter.SHARED_ENGRAM_TAIL
            return exporter.physical_state_name(name.split(".", 1)[1])[0]

        def canonical_output(name):
            if name.endswith(".engram_tail.next"):
                return exporter.SHARED_ENGRAM_TAIL_NEXT
            name = name[:-len(".next")] if name.endswith(".next") else name
            return exporter.physical_state_name(name.split(".", 1)[1])[1]

        def initial_states(input_names):
            states = {}
            for slot in facts["artifacts"]["full"]["state_slots"]:
                init = slot.get("init", {"kind": "zeros"})
                kind = init.get("kind", "zeros")
                if kind == "zeros":
                    value = np.zeros(slot["shape"], np.float32)
                elif kind == "neg_inf":
                    value = np.full(slot["shape"], -np.inf, np.float32)
                elif kind == "value":
                    value = np.full(slot["shape"], init["value"], np.int64)
                else:  # pragma: no cover - frozen facts
                    raise CheckFailure("equivalence: unknown state init " + kind)
                name = canonical_input(slot["name"])
                if name in input_names:
                    states[name] = value
            return states

        stats = {"float_elements": 0, "float_failures": 0, "discrete": 0,
                 "discrete_failures": 0, "max_abs": 0.0, "tokens": 0,
                 "rank_elements": 0, "no_hit_rows": 0}
        failures_before = len(self.failures)

        def fail(message):
            self.failures.append(message)

        rank_reference = {}
        routing_kinds = ("moe_experts", "moe_weights", "compress_idx", "candidates")
        if phases:
            with np.load(self.generated / "reference.npz") as arrays:
                rank_reference = {key: arrays[key] for key in arrays
                                  if ".rank." in key or key.rsplit(".", 1)[-1] in routing_kinds}
        with tempfile.TemporaryDirectory(prefix="spec272-equivalence-") as directory:
            probe_path = Path(directory) / "canonical-source.onnx"
            probe_path.write_bytes(model.SerializeToString())
            session = ort.InferenceSession(str(probe_path),
                                           sess_options=session_options,
                                           providers=["CPUExecutionProvider"])
            input_names = {value.name for value in session.get_inputs()}
            output_names = {value.name for value in session.get_outputs()}

            def rows_compared(name, outputs):
                base = name[:-len(".next")]
                suffix = base.rsplit(".", 1)[1]
                layer = int(base.split(".")[1][len("layer"):])
                cursor_name = ("role0.layer0.window_cursor.next"
                               if layer < CANONICAL_CUT
                               else "role1.layer4.window_cursor.next")
                cursor = int(outputs[cursor_name].reshape(-1)[0])
                if suffix == "window_kv":
                    return min(cursor, int(outputs[name].shape[1])) * int(
                        np.prod(outputs[name].shape[2:]))
                if suffix in ("kv_state", "score_state"):
                    ratio = int(outputs[name].shape[1])
                    return (cursor % ratio) * int(np.prod(outputs[name].shape[2:]))
                return None

            def compare(outputs, canonical_name, expected, label):
                if canonical_name not in output_names:
                    fail("equivalence: " + label + " missing output " +
                         canonical_name)
                    return
                actual = outputs[canonical_name]
                if actual.shape != expected.shape:
                    fail("equivalence: " + label + " shape differs for " +
                         canonical_name)
                    return
                if expected.dtype == np.bool_ or np.issubdtype(expected.dtype,
                                                               np.integer):
                    bad = int((actual != expected).sum())
                    stats["discrete"] += actual.size
                    stats["discrete_failures"] += bad
                    if bad:
                        fail("equivalence: " + label + " discrete mismatch " +
                             canonical_name)
                    return
                rows = rows_compared(canonical_name, outputs) \
                    if canonical_name.endswith(".next") else None
                left = actual.reshape(-1)
                right = expected.reshape(-1)
                if rows is not None:
                    left = left[:rows]
                    right = right[:rows]
                delta = np.abs(left.astype(np.float64) -
                               right.astype(np.float64))
                excess = delta - (atol + rtol * np.abs(right.astype(np.float64)))
                bad = int((excess > 0).sum())
                stats["float_elements"] += left.size
                stats["float_failures"] += bad
                if left.size and np.isfinite(delta).all():
                    stats["max_abs"] = max(stats["max_abs"], float(delta.max()))
                if bad:
                    fail("equivalence: " + label + " float mismatch " +
                         canonical_name)

            for case in ("main", "short"):
                steps = len(reference["cases"][case]["artifacts"]["full"]["steps"])
                states = initial_states(input_names)
                for step in range(steps):
                    descriptor, full_reference = read_step(case, "full", step)
                    feed = {"input_ids": np.array(descriptor["input_ids"],
                                                 np.int64).reshape(1, -1)}
                    feed.update(states)
                    values = session.run(None, feed)
                    outputs = {output.name: value
                               for output, value in zip(session.get_outputs(),
                                                        values)}
                    label = case + "/step" + str(step)
                    if phases:
                        for row in facts["layer_schedule"]:
                            layer = row["layer"]
                            role = "role0" if layer < CANONICAL_CUT else "role1"
                            kinds = list(routing_kinds[:2])
                            if row["compress_ratio"]:
                                kinds.append("compress_idx")
                            if row["candidate_source"]:
                                kinds.append("candidates")
                            for kind in kinds:
                                expected = rank_reference[f"{case}.step{step}.layer{layer}.{kind}"]
                                compare(outputs, f"{role}.diag.L{layer}.{kind}", expected,
                                        label + ":routing")
                    for phase in phases:
                        layer, name = phase["layer"], phase["phase"]
                        key = f"{case}.step{step}.layer{layer}"
                        wanted = f"{key}.rank.{name}"
                        ports = [(str(rank["rank"]), rank["partial"]) for rank in phase["ranks"]]
                        ports.append(("sum", phase["output"]))
                        for rank, port in ports:
                            expected = rank_reference.get(f"{wanted}.{rank}")
                            self.require(expected is not None,
                                         f"equivalence: missing partial reference {wanted}.{rank}")
                            actual = outputs[port]
                            self.check(np.isfinite(actual).all(), f"equivalence: nonfinite {port}")
                            compare(outputs, port, expected, f"{label}:rank-{name}-{rank}")
                            stats["rank_elements"] += expected.size
                            if name == "routed-experts" and rank != "sum":
                                experts = rank_reference[f"{key}.moe_experts"][0]
                                half = facts["config"]["n_routed_experts"] // 2
                                no_hit = ~np.any(experts // half == int(rank), axis=1)
                                self.check((actual[no_hit] == 0).all(),
                                           f"equivalence: nonzero unselected rank {port}")
                                stats["no_hit_rows"] += int(no_hit.sum())
                    compare(outputs, "logits", full_reference["full.logits"],
                            label + ":FULL")
                    compare(outputs, "role1.epoch_input.h",
                            full_reference["full.epoch_output.h"],
                            label + ":FULL")
                    compare(outputs, "role1.epoch_input.pre_mix",
                            full_reference["full.epoch_output.pre_mix"],
                            label + ":FULL")
                    for name, expected in full_reference.items():
                        if not name.endswith(".next"):
                            continue
                        compare(outputs, canonical_output(name), expected,
                                label + ":FULL")
                    for artifact in ("role0", "role1"):
                        _, role_reference = read_step(case, artifact, step)
                        for name, expected in role_reference.items():
                            if not name.endswith(".next"):
                                continue
                            if name.endswith("engram_tail.next"):
                                # The pipeline keeps one shared tail state in
                                # role0; both exported tails are the same value.
                                compare(outputs, "role0.engram_tail.next",
                                        expected, label + ":" + artifact)
                                continue
                            compare(outputs, canonical_output(name), expected,
                                    label + ":" + artifact)
                        if artifact == "role0":
                            compare(outputs, "role1.epoch_input.h",
                                    role_reference["role0.epoch_output.h"],
                                    label + ":role0-boundary")
                            compare(outputs, "role1.epoch_input.pre_mix",
                                    role_reference["role0.epoch_output.pre_mix"],
                                    label + ":role0-boundary")
                    token = int(np.argmax(outputs["logits"][0, -1]))
                    stats["tokens"] += 1
                    if token != descriptor["expected_token"]:
                        fail("equivalence: " + label + " greedy token " +
                             str(token) + " != " + str(descriptor["expected_token"]))
                    states = {name[:-len(".next")]: value
                              for name, value in outputs.items()
                              if name.endswith(".next") and
                              name[:-len(".next")] in input_names}
        self.check(stats["float_elements"] > 25000 and
                   stats["float_failures"] == 0 and
                   stats["discrete"] > 150 and
                   stats["discrete_failures"] == 0 and
                   stats["tokens"] == 7 and
                   len(self.failures) == failures_before,
                   "equivalence: canonical source matches the independent reference "
                   "(floats=%d failures=%d discrete=%d failures=%d tokens=%d max=%g)" %
                   (stats["float_elements"], stats["float_failures"],
                    stats["discrete"], stats["discrete_failures"],
                    stats["tokens"], stats["max_abs"]))
        if phases:
            self.check(stats["rank_elements"] > 0, "equivalence: empty rank comparison")
            if source["parallel_layout"] in ("ep", "tp-ep"):
                self.check(stats["no_hit_rows"] > 0, "equivalence: no unselected expert rank cases")
            self.notes.append("rank equivalence: elements=%d unselectedExpertRows=%d" %
                              (stats["rank_elements"], stats["no_hit_rows"]))
        self.notes.append(
            "equivalence: floats=%d failures=%d discrete=%d failures=%d "
            "tokens=%d maxAbs=%.9g" %
            (stats["float_elements"], stats["float_failures"],
             stats["discrete"], stats["discrete_failures"], stats["tokens"],
             stats["max_abs"]))

    def check_parallel_source(self, source: dict) -> None:
        import numpy as np
        from onnx import numpy_helper

        mode = source["parallel_layout"]
        self.require(mode in ("tp", "ep", "tp-ep"), "rank source: unknown layout")
        self.require(isinstance(source["parallel_phases"], list), "rank source: missing phases")
        facts = json.loads((self.generated / "facts.json").read_text())
        self.check(mode == facts.get("parallel_layout"), "rank source: fixture layout binding")
        model = onnx.load(str(self.generated / source["file"]))
        graph = model.graph
        weights = {tensor.name: numpy_helper.to_array(tensor) for tensor in graph.initializer}
        nodes = list(graph.node)
        consumers = {}
        producers = {}
        for index, node in enumerate(nodes):
            for name in node.input:
                consumers.setdefault(name, set()).add(index)
            for name in node.output:
                producers[name] = index
        external = {value.name for value in graph.output}
        typed = {value.name for value in (*graph.input, *graph.output, *graph.value_info)}
        expected = set()
        for row in facts["layer_schedule"]:
            layer = row["layer"]
            if mode in ("tp", "tp-ep"):
                expected.update({(layer, "attention"), (layer, "shared-expert")})
                if row["index_source"]:
                    expected.add((layer, "index-score"))
            if mode in ("ep", "tp-ep"):
                expected.add((layer, "routed-experts"))
        active_phases = set()
        assigned = set()
        slices_by_phase = {
            "attention": {"wq_b": 1, "attn_sink": 0, "wo_a": 0, "wo_b": 0},
            "index-score": {"idx.wq_b": 1, "idx.weights": 1},
            "shared-expert": {"moe.shared.w1": 1, "moe.shared.w3": 1, "moe.shared.w2": 0},
        }
        with np.load(self.generated / "weights.npz") as frozen:
            for phase in source["parallel_phases"]:
                layer, operation = phase["layer"], phase["phase"]
                label = f"rank source: layer {layer} {operation}"
                self.require((layer, operation) in expected - active_phases,
                             label + " unexpected or duplicated phase")
                active_phases.add((layer, operation))
                join = phase["sum_node_index"]
                self.require(join in range(len(nodes)) and join not in assigned,
                             label + " invalid reduction owner")
                assigned.add(join)
                add = nodes[join]
                ranks = phase["ranks"]
                self.require([branch["rank"] for branch in ranks] == [0, 1],
                             label + " does not bind both ranks in order")
                self.check(add.op_type == "Add" and
                           list(add.input) == [branch["partial"] for branch in ranks] and
                           list(add.output) == [phase["output"]],
                           label + " binds the real reduction")
                for branch in ranks:
                    rank = branch["rank"]
                    owned = set(branch["node_indices"])
                    self.require(owned and len(owned) == len(branch["node_indices"]) and
                                 not assigned & owned and min(owned) >= 0 and max(owned) < join,
                                 label + " invalid node ownership")
                    assigned.update(owned)
                    input_names = {name for i in owned for name in nodes[i].input if name}
                    inputs = {name for name in input_names - weights.keys()
                              if producers.get(name) not in owned}
                    outputs = {name for i in owned for name in nodes[i].output
                               if name in external or consumers.get(name, set()) - owned}
                    self.check(inputs == set(branch["inputs"]) and
                               outputs == set(branch["outputs"]) and
                               (inputs | outputs) <= typed and branch["partial"] in outputs,
                               label + f" rank {rank} has the exact typed frontier")
                    materials = {name for name in input_names & weights.keys()
                                 if name.startswith(f"L{layer}.")}
                    if operation in slices_by_phase:
                        slices = slices_by_phase[operation]
                        pairs = {f"L{layer}.{key}.rank{rank}": (f"L{layer}.{key}", axis)
                                 for key, axis in slices.items()}
                        self.check(materials == pairs.keys(),
                                   label + f" rank {rank} owns exactly its projections")
                        for name, (original, axis) in pairs.items():
                            wanted = np.split(frozen[original], 2, axis=axis)[rank]
                            self.check(name in weights and np.array_equal(weights[name], wanted),
                                       label + f" {name} matches its frozen slice")
                    else:
                        count = facts["config"]["n_routed_experts"] // 2
                        wanted = {f"L{layer}.moe.e{e}.w{w}"
                                  for e in range(rank * count, (rank + 1) * count)
                                  for w in (1, 2, 3)}
                        self.check(materials == wanted and all(
                            np.array_equal(weights[name], frozen[name]) for name in wanted),
                            label + f" rank {rank} owns exactly its frozen experts")
        self.check(active_phases == expected, "rank source: complete phase coverage")

    # -- driver ------------------------------------------------------------
    def run(self) -> int:
        index_path = self.generated / "catalog-files.json"
        self.require(index_path.is_file(),
                     "missing generated/catalog-files.json; run export_catalog.py")
        index = json.loads(index_path.read_text(encoding="utf-8"))
        self.index = index
        self.check(index.get("schema") ==
                   "ndnsf.spec272.deepseek_v41_toy.catalog_export/1",
                   "catalog-files: schema")
        self.check(set(index.get("layouts", {})) == {"full", "pp"},
                   "catalog-files: both layouts")
        source = index.get("source")
        self.require(isinstance(source, dict), "catalog-files: missing canonical source")
        parallel = {"parallel_layout", "parallel_phases"} if "parallel_layout" in source else set()
        self.check(set(source) == parallel | {
                       "file", "bytes", "digest", "canonical_graph_digest",
                       "canonical_initializer_digest", "initializer_file",
                       "initializer_bytes", "initializer_digest", "node_count",
                       "node_count_per_layer", "boundary_outputs",
                       "dropped_input_declarations", "renamed_duplicate_nodes",
                       "pruned_role1_nodes"},
                   "catalog-files: one canonical source section")
        self.check(isinstance(index.get("asset"), dict) and
                   index["asset"].get("manifest") == "asset-manifest.json" and
                   index["asset"].get("recipe") == "asset-recipe.json" and
                   index["asset"].get("generation_options") ==
                   "generation-options.json",
                   "catalog-files: one sealed asset package")
        self.check(self.file_digest(self.generated / "asset-manifest.json") ==
                   index["asset"]["manifest_digest"],
                   "catalog-files: asset manifest digest")
        self.check(self.file_digest(self.generated / "asset-recipe.json") ==
                   "sha256:" + index["asset"]["recipe_digest"],
                   "catalog-files: asset recipe digest")
        self.check(self.file_digest(self.generated / "generation-options.json") ==
                   "sha256:" + index["asset"]["generation_options_digest"],
                   "catalog-files: generation options digest")
        results = {}
        try:
            if parallel:
                self.check_parallel_source(source)
            for layout in ("full", "pp"):
                info = self.check_layout(layout, index)
                results[layout] = info
                self.check_profile(layout, info)
                entry = index["layouts"][layout]
                self.check(entry.get("layout") == layout and
                           entry.get("catalog") == "catalog-" + layout + ".json" and
                           entry.get("local_profile") ==
                           "local-profile-" + layout + ".json",
                           layout + ": sidecar layout entry")
                self.check(entry.get("node_count") ==
                           index["source"]["node_count"],
                           layout + ": sidecar canonical node count")
                self.check(self.is_digest(entry.get("layout_receipt")),
                           layout + ": sidecar layout receipt")
                self.check(entry.get("facts_digest") ==
                           info["catalog"]["splitter"]["facts_digest"],
                           layout + ": sidecar facts digest")
            self.check_same_source(results)
            self.check_reproducible_export()
            self.check_numeric_equivalence()
        except CheckFailure as error:
            self.failures.append(str(error))
        self.notes.append("checks executed: %d" % self.checks)
        if self.failures:
            print("CATALOG_CHECK: FAIL (%d failures / %d checks)" %
                  (len(self.failures), self.checks))
            for failure in self.failures:
                print("  FAIL " + failure)
            return 1
        print("CATALOG_CHECK: PASS (%d checks)" % self.checks)
        source = index["source"]
        print("  source: file=%s bytes=%d nodes=%d per-layer=%s" %
              (source["file"], source["bytes"], source["node_count"],
               source["node_count_per_layer"]))
        print("    digest=%s" % source["digest"])
        print("    canonical_graph_digest=%s" %
              source["canonical_graph_digest"])
        print("    canonical_initializer_digest=%s" %
              source["canonical_initializer_digest"])
        print("    initializer_asset=%s digest=%s" %
              (source["initializer_file"], source["initializer_digest"]))
        print("    boundary=%s" % source["boundary_outputs"])
        print("    manifest=%s" % index["asset"]["manifest_digest"])
        for layout in ("full", "pp"):
            entry = index["layouts"][layout]
            info = results[layout]
            print("  %s: roles=%s cut=%s boundary=%s state=%s" %
                  (layout, entry["roles"], info["cut"], info["boundary"],
                   entry["state_slots_per_role"]))
            print("    catalog=%s digest=%s" %
                  (entry["catalog"], entry["catalog_digest"]))
            print("    layout_receipt=%s" % entry["layout_receipt"])
            print("    artifact_digests=%s" %
                  {role: values[0] for role, values in
                   entry["artifact_digests_by_role"].items()})
        for note in self.notes:
            print("  " + note)
        return 0


def sealed_manifest(recipe: dict) -> dict:
    return {
        "schema": "ndnsf-model-assets-v1",
        "state": "SEALED",
        "assetId": recipe.get("assetId"),
        "recipeVersion": recipe.get("recipeVersion"),
        "recipeDigest": hashlib.sha256(json.dumps(
            recipe, sort_keys=True, separators=(",", ":")).encode()).hexdigest(),
        "repository": recipe.get("repository"),
        "revision": recipe.get("revision"),
        "license": recipe.get("license"),
        "toolVersions": recipe.get("toolVersions"),
        "transforms": recipe.get("transforms"),
        "modelContract": recipe.get("modelContract"),
        "files": recipe.get("files"),
    }


#: Frozen T03 workload constants (kept local to the checker so a stale export
#: cannot silently re-freeze another sequence).
TOKEN_INPUT = "input_ids"
MAX_CONTEXT_TOKENS = 32
PROMPT_TOKENS = [0, 3, 7, 11, 19, 23, 5]
SHORT_PROMPT_TOKENS = [0]
MAX_NEW_TOKENS = {"main": 4, "short": 3}
CANONICAL_CUT = 4
ENGRAM_LAYERS = [1, 4]
LAYER_COUNT = 8


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generated", type=Path, default=DEFAULT_GENERATED)
    args = parser.parse_args(argv)
    checker = Checker(args.generated.absolute())
    try:
        return checker.run()
    except CheckFailure as error:
        print("CATALOG_CHECK: FAIL (" + str(error) + ")")
        return 1


if __name__ == "__main__":
    sys.exit(main())
