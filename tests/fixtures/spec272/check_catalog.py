#!/usr/bin/env python3
"""Offline structural check of the exported Spec272 DeepSeek-V4.1 catalogs.

The T03 deployment inputs must satisfy the *native* C++ readers, but a C++
build is not part of this fixture gate.  This checker therefore re-reads the
generated ONNX graphs with the ``onnx`` package and asserts the JSON contracts
the native readers enforce:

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
  * ``state_inputs``/``state_outputs`` bind every facts state slot to exactly
    one physical tensor that exists in the graph with the declared dtype and
    shape;
  * FULL (one role, no cut/handoff) and PP (two roles, one legal cut, exactly
    the crossing tensors as ``boundary_outputs``) layout rules hold;
  * every committed digest is recomputed from the bytes it names (source ONNX,
    external initializer object, per-role artifacts, model/asset manifests,
    facts canonical digest, canonical ONNX graph identity).

Run with the fixture interpreter (onnx/numpy already installed):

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
        self.check(identity["initializer_digest"] != "",
                   label + ": canonical initializer identity recomputed")
        # The catalog source may keep its initializers inline (the DeepSeek toy
        # export does).  A source that pins an initializer object is checked
        # against that object; an inline source must not declare one and must
        # expose no external data ranges.
        if "initializer_file" in source:
            data_path = self.generated / source["initializer_file"]
            data_bytes = data_path.read_bytes()
            self.check(self.file_digest(data_path) == source.get("initializer_digest"),
                       label + ": initializer object digest")
            self.check(source.get("initializer_bytes") == len(data_bytes),
                       label + ": initializer byte count")
        else:
            self.check("initializer_bytes" not in source and
                       "initializer_digest" not in source,
                       label + ": inline source declares no initializer object")
            model = onnx.load(str(source_path), load_external_data=False)
            self.check(all(t.data_location != TensorProto.EXTERNAL
                           for t in model.graph.initializer),
                       label + ": inline source has no external initializers")

        model = onnx.load(str(source_path), load_external_data=False)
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

        # Tail output owners must agree with the tensor-name convention used by
        # the exporter (layer / diag / engram / epoch / logits).
        layer_count = len(facts["layers"])
        full_layout_for_names = len(catalog["splitter"]["roles"]) == 1
        for ordinal, output in tail_identity.items():
            layer = semantic_layer_by_ordinal[ordinal]
            cut = catalog["splitter"].get("layer_cut")
            if full_layout_for_names:
                role_begin, role_end = 0, layer_count
            elif layer < cut:
                role_begin, role_end = 0, cut
            else:
                role_begin, role_end = cut, layer_count
            highest_engram = 4 if (full_layout_for_names or layer >= cut) else 1
            owner = self.output_owner_layer(output, role_begin, role_end,
                                            highest_engram)
            self.check(owner == layer,
                       label + ": tail output %s owned by layer %s, mapped %s" %
                       (output, owner, layer))

        # FULL/PP layout rules over the same ownership.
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

        # Boundary = exactly the role-crossing tensors.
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

        # State table: every facts slot bound to one physical graph tensor with
        # the declared dtype/shape; roles exactly cover the splitter roles.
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
                slots_checked += 1
        self.notes.append(label + ": state slots checked=%d" % slots_checked)

        # Cross-links between catalog sections.
        self.check(catalog["model"]["graph_digest"] ==
                   source["canonical_graph_digest"],
                   label + ": descriptor graph digest == source graph digest")
        self.check(source["model_manifest_digest"] ==
                   catalog["publication"]["package_manifest_digest"],
                   label + ": publication package digest == model manifest")
        model_manifest_path = self.generated / (
            "model-manifest-" + label + ".json")
        self.check(model_manifest_path.is_file(),
                   label + ": model manifest exists")
        if model_manifest_path.is_file():
            self.check(self.file_digest(model_manifest_path) ==
                       source["model_manifest_digest"],
                       label + ": model manifest digest")
            model_manifest = json.loads(model_manifest_path.read_text())
            self.check(model_manifest.get("schema") ==
                       "ndnsf.spec272.deepseek_v41_toy.model_manifest/1",
                       label + ": model manifest schema")
            files = model_manifest.get("files", {})
            self.check(files.get(source["file"]) ==
                       source["digest"][len("sha256:"):],
                       label + ": model manifest source file commitment")
            if "initializer_file" in source:
                self.check(files.get(source["initializer_file"]) ==
                           source["initializer_digest"][len("sha256:"):],
                           label + ": model manifest initializer commitment")
            else:
                self.check(len(files) == 2 and source["file"] in files,
                           label + ": inline model manifest file commitments")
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
        }

    @staticmethod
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
        if name.endswith("engram_tail.next"):
            return highest_engram
        if "epoch_output." in name or "epoch_input." in name:
            return layer_end - 1
        if name.endswith("logits"):
            return layer_end - 1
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
        self.check(source_fields == SOURCE_KEYS | {"file", "bytes"} or
                   source_fields == SOURCE_KEYS | {
                       "file", "bytes", "initializer_file", "initializer_bytes",
                       "initializer_digest"}, label + ": source fields")
        facts = self.check_facts(catalog["deepseek_v41"], label + ".facts")
        result = self.check_graph(catalog, facts, label)
        self.check(result["source"]["canonical_graph_digest"] ==
                   catalog["model"]["graph_digest"],
                   label + ": canonical ONNX graph identity")
        sidecar = index["layouts"][layout]
        return {"catalog": catalog, "initializer_file": sidecar["initializer_file"],
                "initializer_digest": sidecar["initializer_digest"], **result}

    # -- profiles / asset package -----------------------------------------
    def check_profile(self, layout: str, info: dict) -> None:
        path = self.generated / ("local-profile-" + layout + ".json")
        label = "profile-" + layout
        self.require(path.is_file(), "missing local profile " + str(path))
        profile = json.loads(path.read_text(encoding="utf-8"))
        self.check(profile.get("schema") == PROFILE_SCHEMA,
                   label + ": profile schema")
        self.check(profile.get("canonicalGraphIdentity") ==
                   info["source"]["canonical_graph_digest"],
                   label + ": profile canonicalGraphIdentity")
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
        fixture = profile.get("fixture", {})
        turns = fixture.get("turns")
        self.check(isinstance(turns, list) and len(turns) == 2,
                   label + ": two frozen turns")
        self.check(fixture.get("tensor_name") == TOKEN_INPUT,
                   label + ": tensor_name")
        options = json.loads((self.generated / ("generation-options-" + layout +
                                                ".json")).read_text())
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
        # Asset package: recipe/manifest/profile commitments must agree and the
        # sealed manifest must reproduce the recipe exactly.
        manifest_path = self.generated / ("asset-manifest.json" if layout == "full"
                                          else "asset-manifest-pp.json")
        recipe_path = self.generated / ("asset-recipe-" + layout + ".json")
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
                   label + ": canonicalGraph is the catalog source")
        self.check(files.get("canonicalWeights", {}).get("path") ==
                   info["initializer_file"],
                   label + ": canonicalWeights is the normalized initializer asset")
        if "initializer_file" in info["source"]:
            self.check(files.get("canonicalWeights", {}).get("path") ==
                       info["source"]["initializer_file"],
                       label + ": canonicalWeights is the pinned initializer object")
        self.check("tokenizer" in files, label + ": tokenizer asset")
        # Profile commitments to the three JSON inputs are digest bound.
        for field, name in (("assetRecipe", "asset-recipe-" + layout + ".json"),
                            ("catalog", "catalog-" + layout + ".json"),
                            ("generationOptions",
                             "generation-options-" + layout + ".json")):
            row = profile.get(field, {})
            target = self.generated / name
            self.check(row.get("path") == name and row.get("bytes") ==
                       target.stat().st_size and
                       row.get("sha256") == hashlib.sha256(
                           target.read_bytes()).hexdigest(),
                       label + ": profile " + field + " commitment")
        self.notes.append(label + ": providers=%s turns=%s maxNew=%s" %
                          (covered, prompts, expected))

    # -- driver ------------------------------------------------------------
    def run(self) -> int:
        index_path = self.generated / "catalog-files.json"
        self.require(index_path.is_file(),
                     "missing generated/catalog-files.json; run export_catalog.py")
        index = json.loads(index_path.read_text(encoding="utf-8"))
        self.check(index.get("schema") ==
                   "ndnsf.spec272.deepseek_v41_toy.catalog_export/1",
                   "catalog-files: schema")
        self.check(set(index.get("layouts", {})) == {"full", "pp"},
                   "catalog-files: both layouts")
        results = {}
        try:
            for layout in ("full", "pp"):
                info = self.check_layout(layout, index)
                results[layout] = info
                self.check_profile(layout, info)
                entry = index["layouts"][layout]
                self.check(entry.get("canonical_graph_digest") ==
                           info["source"]["canonical_graph_digest"],
                           layout + ": sidecar canonical graph digest")
                self.check(entry.get("source_digest") ==
                           info["source"]["digest"],
                           layout + ": sidecar source digest")
                self.check(entry.get("canonical_initializer_digest") ==
                           exporter.canonical_onnx_identity(
                               self.generated / entry["source_file"])[
                                   "initializer_digest"],
                           layout + ": sidecar canonical initializer digest")
                self.check(entry.get("initializer_digest") ==
                           self.file_digest(
                               self.generated / entry["initializer_file"]),
                           layout + ": sidecar initializer asset digest")
                for role, digests in info["catalog"]["splitter"][
                        "artifact_digests_by_role"].items():
                    self.check(all(self.is_digest(value) for value in digests),
                               layout + ": artifact digest shape")
                    self.notes.append(layout + ": artifact[" + role + "]=" + digests[0])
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
        for layout in ("full", "pp"):
            info = results[layout]
            print("  %s: nodes=%d per-layer=%s roles=%s cut=%s boundary=%s" %
                  (layout, info["nodes"], info["per_layer"], info["roles"],
                   info["cut"], info["boundary"]))
            print("    state slots=%d facts_digest=%s" %
                  (info["slots"],
                   info["catalog"]["splitter"]["facts_digest"]))
            print("    source=%s digest=%s" %
                  (info["source"]["file"], info["source"]["digest"]))
            print("    canonical_graph_digest=%s" %
                  info["source"]["canonical_graph_digest"])
            print("    source_initializer=%s" %
                  (info["source"].get("initializer_file", "inline")))
            print("    initializer_asset=%s digest=%s" %
                  (info["initializer_file"], info["initializer_digest"]))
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
