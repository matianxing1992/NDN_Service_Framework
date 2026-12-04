#!/usr/bin/env python3
"""Compile the Qwen4-35B-A3B text checkpoint to a stateful CPU ONNX source graph."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import shutil

import onnx
from onnx import TensorProto as T, helper

from model_assets import contained_file, file_digest, read_json, sealed_manifest, verify_file


REVISION = "849378c8db0d4537b7c6731738147378729d8920"
CONFIG_SHA256 = "14f1a7430d1af641c545ad54bff3c0541994dc5a8061cd58245ff6f484a0b1ba"
SOURCE_LOCK = Path(__file__).resolve().parent / "recipes/qwen4-35b-a3b-source.json"
DOMAIN = "ndnsf.qwen4"
TEXT = "model.language_model."
PLE_TABLE = TEXT + "layers.1.ple.ple_embedding.ngram_embedding.weight"
FULL_PLE_ROWS = 160003584
SIDE_CAR = "model.onnx.data"
SEQUENCE = "seq"


class FullGraph:
    def __init__(self, config, initializers, sidecar_bytes, ple_rows):
        self.config = config
        self.hidden = config["hidden_size"]
        self.streams = config["hc_count"]
        self.channels = self.hidden * self.streams
        self.lowrank = config["hc_lowrank"]
        self.vocab = config["vocab_size"]
        self.weights = {tensor.name: tensor for tensor in initializers}
        if len(self.weights) != len(initializers):
            raise ValueError("QWEN4_GRAPH_DUPLICATE_WEIGHT")
        self.sidecar_bytes = sidecar_bytes
        self.ple_rows = ple_rows
        self.initializers = []
        self.inputs = [helper.make_tensor_value_info("input_ids", T.INT64, [1, SEQUENCE])]
        self.outputs = []
        self.values = []
        self.nodes = []
        self.states = {}

    def op(self, kind, inputs, output, *, custom=False, **attrs):
        outputs = [output] if isinstance(output, str) else output
        self.nodes.append(helper.make_node(kind, inputs, outputs,
                                           domain=DOMAIN if custom else "", **attrs))
        return output

    def constant(self, name, values, dtype=T.INT64, scalar=False):
        self.initializers.append(helper.make_tensor(name, dtype, [] if scalar else [len(values)], values))
        return name

    def state(self, name, shape, dtype=T.FLOAT, next_shape=None):
        successor = name + ".next"
        self.inputs.append(helper.make_tensor_value_info(name, dtype, shape))
        self.outputs.append(helper.make_tensor_value_info(successor, dtype,
                                                         next_shape if next_shape is not None else shape))
        self.states[name] = successor
        return name, successor

    def weight(self, name, shape, *, bf16=False, rows=None):
        original = self.weights.get(name)
        if original is None:
            raise ValueError(f"QWEN4_GRAPH_MISSING_WEIGHT: {name}")
        tensor = T()
        tensor.CopyFrom(original)
        fields = {item.key: item.value for item in tensor.external_data}
        width_by_type = {T.BFLOAT16: 2} if bf16 else {T.BFLOAT16: 2, T.FLOAT: 4}
        if (tensor.data_type not in width_by_type or tuple(tensor.dims) != tuple(shape) or
                tensor.data_location != T.EXTERNAL or tensor.raw_data or
                len(tensor.external_data) != 3 or set(fields) != {"location", "offset", "length"} or
                fields["location"] != SIDE_CAR):
            raise ValueError(f"QWEN4_GRAPH_WEIGHT_CONTRACT: {name}, expected {shape}")
        offset, length = (int(fields[key]) for key in ("offset", "length"))
        size = math.prod(shape) * width_by_type[tensor.data_type]
        if offset < 0 or length != size or offset + length > self.sidecar_bytes:
            raise ValueError(f"QWEN4_GRAPH_WEIGHT_RANGE: {name}")
        if rows is not None:
            begin, end = rows
            if not 0 <= begin < end <= shape[0]:
                raise ValueError(f"QWEN4_GRAPH_EXPERT_RANGE: {name}")
            row_bytes = size // shape[0]
            tensor.name += f".{begin}-{end}"
            tensor.dims[0] = end - begin
            for item in tensor.external_data:
                if item.key == "offset":
                    item.value = str(offset + begin * row_bytes)
                elif item.key == "length":
                    item.value = str((end - begin) * row_bytes)
        self.initializers.append(tensor)
        if not bf16 and tensor.data_type == T.BFLOAT16:
            return self.op("Cast", [tensor.name], tensor.name + ".fp32", to=T.FLOAT)
        return tensor.name

    def mix(self, activation, source, name, with_injection=True):
        weights = [
            self.weight(source + ".hc_norm.weight", (self.channels,)),
            self.weight(source + ".input_mix_weight_down.weight", (self.lowrank, self.channels)),
            self.weight(source + ".input_mix_weight_up.weight", (self.channels, self.lowrank)),
        ]
        if with_injection:
            weights.append(self.weight(source + ".block_inject_weight.weight", (self.streams, self.channels)))
            weights.append("enable_injection")
            outputs = [name + ".mixed", name + ".injection"]
        else:
            weights.extend(("no_injection", "no_injection"))
            outputs = [name + ".mixed"]
        return self.op("HcMix", [activation, *weights, "hc_mix"], outputs, custom=True)

    def embed(self):
        embedding = self.weight(TEXT + "embed_tokens.weight", (self.vocab, self.hidden), bf16=True)
        self.op("Squeeze", ["input_ids", "axis_0"], "ple_input_ids")
        self.op("PleGather", ["ple_input_ids", embedding], "embedding.bf16", custom=True)
        self.op("Cast", ["embedding.bf16"], "embedding", to=T.FLOAT)
        self.op("Unsqueeze", ["embedding", "axis_1"], "embedding.stream")
        return self.op("Tile", ["embedding.stream", "stream_repeats"], "hcut")

    def ple(self, activation, source, layer, ple_index):
        config = self.config
        prefix = layer + ".ple"
        recent, recent_next = self.state(prefix + ".recent.r0", [2], T.INT64)
        conv, conv_next = self.state(prefix + ".conv", [self.channels * 9])
        eos = config["eos_token_id"]
        if isinstance(eos, list):
            eos = eos[0]
        ngram = self.constant(prefix + ".ngram", [
            self.vocab, eos, config["ngram_vocab_size_base"], 3, 8, ple_index, config.get("seed", 1234), 0,
        ])
        embed = config["ple_embed_dim"]
        table = self.weight(PLE_TABLE, (self.ple_rows, embed // 16), bf16=True)
        params = [
            ("key_proj.weight", (self.channels, embed)), ("value_proj.weight", (self.hidden, embed)),
            ("norm_key.weight", (self.channels,)), ("norm_query.weight", (self.channels,)),
            ("norm_conv.weight", (self.channels,)), ("conv1d.weight", (self.channels, 1, 4)),
        ]
        weight = [self.weight(source + ".ple." + name, shape) for name, shape in params]
        self.op("PleNgramContext", ["ple_input_ids", recent, ngram], prefix + ".ids", custom=True)
        self.op("PleLayer", [activation, prefix + ".ids", table, *weight, conv, "ple_layer"],
                [prefix + ".output", conv_next], custom=True)
        self.op("Concat", [recent, "ple_input_ids"], prefix + ".history", axis=0)
        self.op("Slice", [prefix + ".history", "last_two", "through_end"], recent_next)
        return self.op("Add", [activation, prefix + ".output"], prefix + ".hidden")

    def gated_delta(self, activation, source, layer):
        config = self.config
        kh, vh = config["linear_num_key_heads"], config["linear_num_value_heads"]
        kd, vd = config["linear_key_head_dim"], config["linear_value_head_dim"]
        qkv = 2 * kh * kd + vh * vd
        conv, conv_next = self.state(layer + ".gdn.conv", [qkv * 3])
        recurrent, recurrent_next = self.state(layer + ".gdn.recurrent", [vh * kd * vd])
        params = [
            ("in_proj_qkv.weight", (qkv, self.hidden)), ("in_proj_z.weight", (vh * vd, self.hidden)),
            ("in_proj_b.weight", (vh, self.hidden)), ("in_proj_a.weight", (vh, self.hidden)),
            ("conv1d.weight", (qkv, 1, 4)), ("out_proj.weight", (self.hidden, vh * vd)),
            ("norm.weight", (vd,)), ("A_log", (vh,)), ("dt_bias", (vh,)),
        ]
        weight = [self.weight(source + ".linear_attn." + name, shape) for name, shape in params]
        output = layer + ".attention"
        self.op("GatedDelta", [activation, *weight, conv, recurrent, "gdn"],
                [output, conv_next, recurrent_next], custom=True)
        return output

    def position_frequencies(self, first_qsa, *, prefix="", received_positions=False,
                             include_parameters=True):
        raw_past = f"layer{first_qsa}.qsa.raw"
        self.op("Shape", [raw_past], prefix + "prefix_shape")
        self.op("Shape", ["ple_input_ids"], prefix + "turn_shape")
        self.op("Gather", [prefix + "prefix_shape", "zero"], prefix + "prefix_extent")
        self.op("Gather", [prefix + "turn_shape", "zero"], prefix + "turn_extent")
        self.op("Add", [prefix + "prefix_extent", prefix + "turn_extent"], prefix + "position_end")
        if not received_positions:
            self.op("Range", [prefix + "prefix_extent", prefix + "position_end", "one"], prefix + "text_positions")
        self.op("Range", ["zero", prefix + "position_end", "one"], prefix + "all_text_positions")
        if include_parameters:
            rope = self.config["rope_parameters"]
            rot_dim = int(self.config["head_dim"] * rope["partial_rotary_factor"])
            half = rot_dim // 2
            axes = [1] * half
            for axis in (1, 2):
                for index in range(axis, min(half, 3 * rope["mrope_section"][axis]), 3):
                    axes[index] = axis + 1
            self.constant("rope_axes", axes)
            self.constant("rope_inverse", [rope["rope_theta"] ** (-2 * i / rot_dim) for i in range(half)],
                          T.FLOAT)
        for source, position, kind in (
            (prefix + "text_positions", "position_ids" if received_positions else prefix + "position_ids", "query"),
            (prefix + "all_text_positions", prefix + "history_position_ids", "history"),
        ):
            target = prefix + kind
            if not received_positions or kind == "history":
                self.op("Unsqueeze", [source, "axis_0"], target + ".row")
                self.op("Tile", [target + ".row", "position_repeats"], position)
            self.op("Gather", [position, "rope_axes"], target + ".axes")
            self.op("Transpose", [target + ".axes"], target + ".positions", perm=[1, 0])
            self.op("Cast", [target + ".positions"], target + ".fp32", to=T.FLOAT)
            self.op("Mul", [target + ".fp32", "rope_inverse"], target + ".phase")
            for node in ("Cos", "Sin"):
                name = target + "." + node.lower()
                self.op(node, [target + ".phase"], name + ".half")
                self.op("Concat", [name + ".half", name + ".half"], name, axis=1)

    def qsa_attention(self, activation, source, layer, rotary=""):
        config = self.config
        attention = source + ".self_attn."
        qh, kh, dim = config["num_attention_heads"], config["num_key_value_heads"], config["head_dim"]
        iqh, ikh, idim = config["indexer_n_heads"], config["indexer_kv_heads"], config["indexer_head_dim"]
        prefix = layer + ".qsa"
        raw, raw_next = self.state(prefix + ".raw", ["past", ikh * idim], next_shape=["total", ikh * idim])
        qk_params = [
            ("index_qk_proj.weight", ((iqh + ikh) * idim, self.hidden)),
            ("q_layernorm.weight", (idim,)), ("k_layernorm.weight", (idim,)),
        ]
        project, norm_q, norm_k = [self.weight(attention + "indexer." + name, shape)
                                   for name, shape in qk_params]
        query_rotation = [rotary + "query.cos", rotary + "query.sin"]
        self.op("QsaProject", [activation, project, norm_q, norm_k, *query_rotation, "qsa_project"],
                [prefix + ".query", prefix + ".raw_new"], custom=True)
        self.op("Concat", [raw, prefix + ".raw_new"], raw_next, axis=0)
        self.op("QsaSelectRopeMask", [prefix + ".query", raw_next, norm_k,
                                      rotary + "history.cos", rotary + "history.sin",
                                      "qsa_select"], prefix + ".mask", custom=True)
        keys, keys_next = self.state(prefix + ".key", ["past", kh * dim], next_shape=["total", kh * dim])
        vals, vals_next = self.state(prefix + ".value", ["past", kh * dim], next_shape=["total", kh * dim])
        params = [
            ("q_proj.weight", (2 * qh * dim, self.hidden)), ("k_proj.weight", (kh * dim, self.hidden)),
            ("v_proj.weight", (kh * dim, self.hidden)), ("o_proj.weight", (self.hidden, qh * dim)),
            ("q_norm.weight", (dim,)), ("k_norm.weight", (dim,)),
        ]
        weight = [self.weight(attention + name, shape) for name, shape in params]
        output = layer + ".attention"
        self.op("Attention", [activation, *weight, *query_rotation, keys, vals,
                              prefix + ".mask", "attention"], [output, keys_next, vals_next], custom=True)
        return output

    def moe(self, activation, source, layer):
        config = self.config
        expert_count, topk = config["num_experts"], config["num_experts_per_tok"]
        ffn = config["moe_intermediate_size"]
        shared = config["shared_expert_intermediate_size"]
        source += ".mlp."
        router = self.weight(source + "gate.weight", (expert_count, self.hidden))
        partials = []
        for rank in range(2):
            begin, end = rank * (expert_count // 2), (rank + 1) * (expert_count // 2)
            partial_config = self.constant(f"{layer}.expert{rank}", [
                10, 0, self.hidden, ffn, end - begin, topk, begin, begin, end, expert_count,
            ])
            gate = self.weight(source + "experts.gate_up_proj", (expert_count, 2 * ffn, self.hidden),
                               bf16=True, rows=(begin, end))
            down = self.weight(source + "experts.down_proj", (expert_count, self.hidden, ffn),
                               bf16=True, rows=(begin, end))
            partials.append(self.op("MoeExpertPartialBf16Local", [activation, router, gate, down, partial_config],
                                    f"{layer}.partial{rank}", custom=True))
        routed = self.op("Add", partials, layer + ".routed0")
        for value in (*partials, routed):
            self.values.append(helper.make_tensor_value_info(value, T.FLOAT, [SEQUENCE, self.hidden]))
        params = [
            ("shared_expert.gate_proj.weight", (shared, self.hidden)),
            ("shared_expert.up_proj.weight", (shared, self.hidden)),
            ("shared_expert.down_proj.weight", (self.hidden, shared)),
            ("shared_expert_gate.weight", (1, self.hidden)),
        ]
        weights = [self.weight(source + name, shape) for name, shape in params]
        shared_out = self.op("MoeShared", [activation, *weights, "shared_expert"],
                             layer + ".shared", custom=True)
        return self.op("Add", [routed, shared_out], layer + ".moe")

    def vocabulary_head(self, activation):
        mixed, = self.mix(activation, TEXT + "hyper_connection_mixer", "final", False)
        weight = self.weight("lm_head.weight", (self.vocab, self.hidden), bf16=True)
        # The full checkpoint's 248,320 rows divide exactly into 512-row tiles.
        tile = math.gcd(self.vocab, 512)
        if tile == self.vocab and tile > 1:
            tile //= 2
        iterations = self.constant("head.iterations", [self.vocab // tile], scalar=True)
        start = self.constant("head.start", [True], T.BOOL, scalar=True)
        out_shape = self.constant("head.output_shape", [-1, self.vocab])
        body = helper.make_graph([
            helper.make_node("Unsqueeze", ["iteration", "head.axis"], ["i"]),
            helper.make_node("Mul", ["i", "head.tile"], ["begin"]),
            helper.make_node("Add", ["begin", "head.tile"], ["end"]),
            helper.make_node("Slice", [weight, "begin", "end", "head.axis"], ["weights_bf16"]),
            helper.make_node("Cast", ["weights_bf16"], ["weights_fp32"], to=T.FLOAT),
            helper.make_node("Gemm", [mixed, "weights_fp32"], ["scores"], transB=1),
            helper.make_node("Identity", ["condition"], ["continue"]),
        ], "tiled-vocabulary", [
            helper.make_tensor_value_info("iteration", T.INT64, []),
            helper.make_tensor_value_info("condition", T.BOOL, []),
        ], [
            helper.make_tensor_value_info("continue", T.BOOL, []),
            helper.make_tensor_value_info("scores", T.FLOAT, [SEQUENCE, tile]),
        ], [
            helper.make_tensor("head.axis", T.INT64, [1], [0]),
            helper.make_tensor("head.tile", T.INT64, [1], [tile]),
        ])
        self.op("Loop", [iterations, start], "head.tiles", body=body)
        self.op("Transpose", ["head.tiles"], "head.ordered", perm=[1, 0, 2])
        self.op("Reshape", ["head.ordered", out_shape], "logits")
        self.outputs.append(helper.make_tensor_value_info("logits", T.FLOAT, [SEQUENCE, self.vocab]))

    def compile(self, *, cut=None, experts_split=False):
        c = self.config
        kinds = c["layer_types"]
        block = c["indexer_compress_ratio"]
        if (c["num_hidden_layers"] != len(kinds) or set(kinds) != {"linear_attention", "full_attention"} or
                c["ple_layer_ids"] != [2] or kinds[1] != "linear_attention" or
                c["ngram_size"] != 3 or c["heads_per_ngram"] != 8 or c["ple_embed_dim"] % 16 or
                c["linear_conv_kernel_dim"] != 4 or c["ple_conv_kernel_size"] != 4 or
                c["indexer_kv_heads"] != 1 or c["num_experts"] % 2 or block <= 0 or
                c["indexer_budget"] < block or c["indexer_budget"] % block):
            raise ValueError("QWEN4_GRAPH_CONFIG")
        for name, values in {
            "axis_0": [0], "axis_1": [1], "stream_repeats": [1, self.streams, 1],
            "position_repeats": [4, 1], "last_two": [-2], "through_end": [2**63 - 1],
            "hc_mix": [5, 0, self.streams, self.hidden, self.lowrank],
            "hc_expand": [4, 0, self.streams, self.hidden],
            "ple_layer": [0, self.streams, self.hidden],
            "gdn": [5, self.hidden, c["linear_num_key_heads"], c["linear_num_value_heads"],
                    c["linear_key_head_dim"], c["linear_value_head_dim"]],
            "attention": [5, self.hidden, c["num_attention_heads"], c["num_key_value_heads"], c["head_dim"]],
            "qsa_project": [5, self.hidden, c["indexer_n_heads"], c["indexer_kv_heads"], c["indexer_head_dim"]],
            "qsa_select": [c["indexer_n_heads"], c["indexer_head_dim"], 0, block, c["indexer_budget"] // block],
            "shared_expert": [5, 0, self.hidden, c["shared_expert_intermediate_size"]],
        }.items():
            self.constant(name, values)
        self.constant("enable_injection", [1], T.FLOAT)
        self.constant("no_injection", [], T.FLOAT)
        self.constant("zero", [0], scalar=True)
        self.constant("one", [1], scalar=True)
        hidden = self.embed()
        first_qsa = kinds.index("full_attention")
        if not experts_split:
            self.position_frequencies(first_qsa)
        downstream = ""
        for index, kind in enumerate(kinds):
            if index == cut:
                cut_node = len(self.nodes)
                cut_states = dict(self.states)
                for name, dtype, shape in (
                    (hidden, T.FLOAT, [SEQUENCE, self.streams, self.hidden]),
                    ("ple_input_ids", T.INT64, [SEQUENCE]),
                    ("position_ids", T.INT64, [4, SEQUENCE]),
                ):
                    self.values.append(helper.make_tensor_value_info(name, dtype, shape))
                self.position_frequencies(kinds.index("full_attention", index), prefix="downstream.",
                                          received_positions=True, include_parameters=False)
                downstream = "downstream."
            source = TEXT + f"layers.{index}"
            layer = f"layer{index}"
            if index == 1:
                hidden = self.ple(hidden, source, layer, 0)
            mixed, injection = self.mix(hidden, source + ".attn_hyper_connection", layer + ".attn")
            if experts_split and kind == "full_attention":
                downstream = layer + ".rotary."
                self.position_frequencies(index, prefix=downstream, include_parameters=index == first_qsa)
            intermediate = (self.gated_delta(mixed, source, layer) if kind == "linear_attention"
                            else self.qsa_attention(mixed, source, layer, downstream))
            hidden = self.op("HcExpand", [hidden, intermediate, injection, "hc_expand"],
                             layer + ".after_attention", custom=True)
            mixed, injection = self.mix(hidden, source + ".mlp_hyper_connection", layer + ".ffn")
            moe = self.moe(mixed, source, layer)
            hidden = self.op("HcExpand", [hidden, moe, injection, "hc_expand"],
                             layer + ".hidden0", custom=True)
        self.vocabulary_head(hidden)
        mode = "full" if cut is None else "pp2"
        graph = helper.make_graph(self.nodes, "Qwen4 text " + mode.upper(), self.inputs, self.outputs,
                                  self.initializers, value_info=self.values)
        model = helper.make_model(graph, ir_version=8, opset_imports=[
            helper.make_opsetid("", 18), helper.make_opsetid(DOMAIN, 1),
        ])
        if cut is None:
            group = dict(id="full", rank=0, layer=0, end=len(kinds),
                         state=list(self.states), nodes=list(range(len(self.nodes))))
            return model, dict(groups=[group], state_pairs=[self.states], layers=len(kinds), mode=mode)
        downstream_states = {key: value for key, value in self.states.items() if key not in cut_states}
        groups = [dict(id="stage0", rank=0, layer=0, end=cut,
                       state=list(cut_states), nodes=list(range(cut_node))),
                  dict(id="stage1", rank=1, layer=cut, end=len(kinds),
                       state=list(downstream_states), nodes=list(range(cut_node, len(self.nodes))))]
        return model, dict(groups=groups, state_pairs=[cut_states, downstream_states],
                           layers=len(kinds), mode=mode)


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def file_row(path):
    return {"path": path.name, "bytes": path.stat().st_size, "sha256": file_digest(path)}


def compile_expert_layout(model, layout, hidden, streams):
    full = model.graph
    states = layout["state_pairs"][0]
    successors = {successor: state for state, successor in states.items()}
    initializers = {tensor.name for tensor in full.initializer}
    producers = {name: index for index, node in enumerate(full.node) for name in node.output}
    nodes, groups, values = [], [], []
    state_pairs = [{}, {}]
    inputs, outputs = [full.input[0]], []
    layers = layout["layers"]

    def name_for_rank(name, rank):
        if (not name or name in ("input_ids", "hcut") or name in initializers or
                name.endswith((".partial0", ".partial1"))):
            return name
        if name.endswith(".routed0"):
            return name[:-1] + str(rank)
        if name in successors:
            return name_for_rank(successors[name], rank) + ".next"
        if name in states:
            stem = name[:-3] if name.endswith(".r0") else name
            return stem + f".r{rank}"
        return name if rank == 0 else name + ".r1"

    def port(rank, original):
        result = onnx.ValueInfoProto()
        result.CopyFrom(original)
        result.name = name_for_rank(result.name, rank)
        return result

    def group(stage, rank, layer, section, state):
        first = len(nodes)
        if stage == "expert" and rank == 1 and layer == 0:
            # Retain the admitted token slice for later local PLE and QSA calls.
            nodes.append(helper.make_node("Identity", ["ple_input_ids"], ["ple_input_ids.r1"]))
        for original in section:
            node = onnx.NodeProto()
            node.CopyFrom(original)
            for bindings in (node.input, node.output):
                bindings[:] = [name_for_rank(name, rank) for name in bindings]
            nodes.append(node)
        groups.append(dict(id=f"layer{layer}.{stage}{rank}", rank=rank, layer=layer,
                           nodes=list(range(first, len(nodes))), state=state))

    input_ports = {value.name: value for value in full.input}
    output_ports = {value.name: value for value in full.output}
    begin = producers["hcut"] + 1
    group("ingress", 0, 0, full.node[:begin], [])
    values.append(helper.make_tensor_value_info("ple_input_ids", T.INT64, [SEQUENCE]))
    values.append(helper.make_tensor_value_info("ple_input_ids.r1", T.INT64, [SEQUENCE]))
    values.append(helper.make_tensor_value_info("hcut", T.FLOAT, [SEQUENCE, streams, hidden]))
    for layer in range(layers):
        prefix = f"layer{layer}."
        end = producers[prefix + "hidden0"] + 1
        partial0 = producers[prefix + "partial0"]
        partial1 = producers[prefix + "partial1"]
        reduction = producers[prefix + "routed0"]
        if not (begin <= partial0 and partial1 == partial0 + 1 and reduction == partial1 + 1 < end):
            raise ValueError("QWEN4_GRAPH_EP2_LAYER_ORDER")
        for rank, expert in enumerate((partial0, partial1)):
            local_ports = []
            for state, successor in states.items():
                if not state.startswith(prefix):
                    continue
                local_input = port(rank, input_ports[state])
                local_output = port(rank, output_ports[successor])
                inputs.append(local_input)
                outputs.append(local_output)
                state_pairs[rank][local_input.name] = local_output.name
                local_ports.append(local_input.name)
            # Each rank uses its already disjoint BF16 expert initializer views.
            group("expert", rank, layer, [*full.node[begin:partial0], full.node[expert]], local_ports)
            values.append(helper.make_tensor_value_info(prefix + f"partial{rank}", T.FLOAT, [SEQUENCE, hidden]))
        for rank in range(2):
            group("sum", rank, layer, [full.node[reduction]], [])
            values.append(helper.make_tensor_value_info(prefix + f"routed{rank}", T.FLOAT, [SEQUENCE, hidden]))
        for rank in range(2):
            if rank == 1 and layer == layers - 1:
                continue
            stop = len(full.node) if layer == layers - 1 else end
            group("output", rank, layer, full.node[reduction + 1:stop], [])
            for suffix, shape in (("after_attention", [SEQUENCE, streams, hidden]),
                                  ("ffn.injection", [SEQUENCE, streams]),
                                  ("ffn.mixed", [SEQUENCE, hidden]),
                                  ("hidden0", [SEQUENCE, streams, hidden])):
                values.append(helper.make_tensor_value_info(name_for_rank(prefix + suffix, rank), T.FLOAT, shape))
        begin = end
    outputs.append(output_ports["logits"])
    graph = helper.make_graph(nodes, "Qwen4 text EP2", inputs, outputs, full.initializer, value_info=values)
    model.graph.CopyFrom(graph)
    return dict(groups=groups, state_pairs=state_pairs, layers=layers, mode="ep2")


def write_official_package(source, output, config, result, mode):
    lock = read_json(SOURCE_LOCK)
    files = {"canonicalGraph": result["graph"], "canonicalWeights": result["weights"]}
    for role, row in lock["metadata"].items():
        path = contained_file(source, row["path"])
        shutil.copyfile(path, output / path.name)
        files[role] = {**row, "path": path.name}
        verify_file(output, files[role])
    generation = read_json(output / files["generationConfig"]["path"])
    recipe = {
        "assetId": "qwen4-35b-a3b-bf16-text", "recipeVersion": 1,
        "repository": lock["repository"], "revision": lock["revision"],
        "license": {"identifier": "Apache-2.0", "repository": lock["repository"],
                    "revision": lock["revision"], "fileRole": "license"},
        "toolVersions": {"onnx": onnx.__version__},
        "transforms": ["pack-locked-safetensors-to-bf16-external-data",
                       f"compile-qwen4-text-{mode}-opset18"],
        "modelContract": {"sourceLockSha256": file_digest(SOURCE_LOCK), "layers": result["layers"],
                          "hiddenSize": config["hidden_size"], "vocabularySize": config["vocab_size"],
                          "eosTokenIds": generation["eos_token_id"]},
        "files": files,
    }
    write_json(output / "graph-receipt.json", result)
    write_json(output / "asset-recipe.json", recipe)
    write_json(output / "asset-manifest.json", sealed_manifest(recipe))


def export(config, weights, receipt, output, *, ple_rows=FULL_PLE_ROWS, source=None, mode="full"):
    # The compiler uses the sealed initializer table and only links the payload.
    # The native source loader authenticates the actual aggregate bytes before use.
    table_file = verify_file(weights, receipt["files"]["initializerTable"])
    weight_row = receipt["files"]["canonicalWeights"]
    if weight_row["path"] != SIDE_CAR:
        raise ValueError("QWEN4_GRAPH_WEIGHT_FILE")
    sidecar = contained_file(weights, SIDE_CAR)
    if sidecar.stat().st_size != weight_row["bytes"]:
        raise ValueError("QWEN4_GRAPH_WEIGHT_FILE_LENGTH")
    if source is not None:
        verify_file(weights, weight_row)
    table = onnx.GraphProto.FromString(table_file.read_bytes())
    model, layout = FullGraph(config, table.initializer, weight_row["bytes"], ple_rows).compile(
        cut=20 if mode == "pp2" else None, experts_split=mode == "ep2")
    if mode == "ep2":
        layout = compile_expert_layout(model, layout, config["hidden_size"], config["hc_count"])
    output.mkdir(mode=0o700)
    try:
        os.link(sidecar, output / SIDE_CAR)
        graph = output / f"stack-{mode}.onnx"
        onnx.save_model(model, graph)
        onnx.checker.check_model(graph)
        layout_path = output / f"stack-{mode}.layout.json"
        layout_path.write_text(json.dumps(layout, indent=2) + "\n", encoding="utf-8")
        result = {"graph": file_row(graph), "layout": file_row(layout_path),
                  "layers": layout["layers"], "states": sum(map(len, layout["state_pairs"])),
                  "revision": receipt["revision"], "weights": weight_row}
        if source is not None:
            write_official_package(source, output, config, result, mode)
        return result
    except BaseException:
        shutil.rmtree(output)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    input_group = parser.add_mutually_exclusive_group(required=True)
    input_group.add_argument("--config", type=Path, help="compile a graph using the frozen config.json")
    input_group.add_argument("--source", type=Path, help="seal deployment assets from the local frozen snapshot")
    parser.add_argument("--weights", type=Path, required=True, help="packed weights directory")
    parser.add_argument("--weights-receipt", type=Path, required=True, help="receipt from the weight packer")
    parser.add_argument("--mode", choices=("full", "pp2", "ep2"), default="full")
    parser.add_argument("--output", type=Path, required=True, help="new directory on the weight filesystem")
    args = parser.parse_args()
    try:
        receipt = read_json(args.weights_receipt)
        if receipt["revision"] != REVISION:
            raise ValueError("QWEN4_GRAPH_SOURCE_REVISION")
        config_path = args.config
        if args.source is not None:
            if receipt.get("sourceLockSha256") != file_digest(SOURCE_LOCK):
                raise ValueError("QWEN4_GRAPH_SOURCE_LOCK_DIGEST")
            config_path = verify_file(args.source, read_json(SOURCE_LOCK)["metadata"]["config"])
        config = config_path.read_bytes()
        if hashlib.sha256(config).hexdigest() != CONFIG_SHA256:
            raise ValueError("QWEN4_GRAPH_CONFIG_DIGEST")
        result = export(json.loads(config)["text_config"], args.weights, receipt, args.output,
                        source=args.source, mode=args.mode)
    except (KeyError, OSError, TypeError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
