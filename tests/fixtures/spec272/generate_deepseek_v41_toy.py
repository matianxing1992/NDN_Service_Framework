#!/usr/bin/env python3
"""Deterministic FP32 isomorphic toy for DeepSeek-V4.1-Flash-1017 (Spec 272, T01 stage 1).

Offline-only fixture generator. It reproduces the mechanism chain of the frozen official
inference sources (``inference_model.py`` / ``inference_engram.py``) at toy scale and emits
a reproducible stateful ONNX artifact set plus a facts JSON. No network, no downloads, no
torch. Deterministic seed: 2721017.

Toy shape (contracts/deepseek-v41.md section 1): 8 layers, hidden 64, 4 heads, latent 16,
RoPE 8, q/o LoRA rank 16/8, mHC 4, two output groups, MoE intermediate 32, 8 routed experts
top-2 plus 1 shared, vocab 64, sliding window 4, max 32 tokens, batch 1. Engram at layers 1
and 4 (2-4 gram, normalized token map, per-layer hash and gate). Compression ratio 1/2 with
the official commit timing. Candidate block 2 / top 2 blocks / index top-k 3.

Layer schedule::

    SWA, Full2, Reuse2, Reindex2  /  Full1+Candidates, Reuse1, Reindex1, Reuse1
    cut at 4 -> role0 = [0,4), role1 = [4,8)

Outputs (``generated/`` by default)::

    deepseek_v41_toy_full.onnx    whole 8-layer stateful graph
    deepseek_v41_toy_role0.onnx   stage 0: layers [0,4), emits h/pre_mix epoch output
    deepseek_v41_toy_role1.onnx   stage 1: layers [4,8), consumes h/pre_mix, emits logits
    tie_probe.onnx                frozen tie-rule negative control
    weights.npz                   all initializer arrays (MatMul-ready orientation)
    facts.json                    schedule, state slots, role split, Engram facts, tokens
    manifest.json                 sha256 of every generated file
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
import unicodedata
import zlib
from pathlib import Path

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper

HERE = Path(__file__).resolve().parent
DEFAULT_OUT = HERE / "generated"
SEED = 2721017
TOY_VERSION = "spec272.deepseek-v41-toy/1"
FACTS_SCHEMA = "ndnsf.spec272.deepseek_v41_toy.facts/1"
# Frozen FP32 comparison budget: float32 has 24-bit significance (~1.2e-7 eps); the toy
# chain is ~10 layers of GEMM/softmax/Sinkhorn with different summation orders between the
# eager NumPy reference and ORT's Eigen kernels, so the frozen budget is 1e-5 absolute and
# 1e-5 relative (~84 ulp at |x| = 1). Measured worst case on this host is 2.2e-6 absolute.
ATOL = 1.0e-5
RTOL = 1.0e-5

CFG = {
    "vocab_size": 64,
    "dim": 64,
    "moe_inter_dim": 32,
    "n_layers": 8,
    "n_heads": 4,
    "head_dim": 16,
    "rope_head_dim": 8,
    "q_lora_rank": 16,
    "o_groups": 2,
    "o_lora_rank": 8,
    "window_size": 4,
    "max_seq_len": 32,
    "max_batch_size": 1,
    "n_routed_experts": 8,
    "n_activated_experts": 2,
    "n_shared_experts": 1,
    "score_func": "sqrtsoftplus",
    "gate_temp": 1.0,
    "norm_topk_prob": True,
    "route_scale": 1.5,
    "swiglu_limit": 10.0,
    "norm_eps": 1e-20,
    "hc_mult": 4,
    "hc_sinkhorn_iters": 20,
    "hc_eps": 1e-6,
    "rope_theta": 10000.0,
    "compress_rope_theta": 160000.0,
    "original_seq_len": 0,
    "index_n_heads": 2,
    "index_head_dim": 8,
    "index_topk": 3,
    "candidate_source_layer": 4,
    "candidate_topk_blocks": 2,
    "candidate_block_size": 2,
    "engram_layer_ids": [1, 4],
    "engram_max_ngram_size": 4,
    "engram_n_heads": 2,
    "engram_head_dim": 8,
    "engram_vocab_size": 11,
    "engram_pad_id": 2,
    "bos_token_id": 0,
    "eos_token_id": 1,
    "pad_token_id": 2,
    "compress_ratios": [0, 2, 2, 2, 1, 1, 1, 1],
    "kv_source_layers": [1, 4],
    "index_source_layers": [1, 3, 4, 6],
}

TOKENS = {
    "prompt": [0, 3, 7, 11, 19, 23, 5],
    "prepend_bos": False,
    "num_outputs": 4,
    "num_decode_steps": 3,
    "stop_on_eos": True,
    "short_prompt": [0],
    "short_num_outputs": 3,
    "short_num_decode_steps": 2,
}

LAYERS = [
    {"layer": 0, "kind": "SWA", "compress_ratio": 0, "kv_source": False,
     "index_source": False, "candidate_source": False, "engram": False},
    {"layer": 1, "kind": "Full2", "compress_ratio": 2, "kv_source": True,
     "index_source": True, "candidate_source": False, "engram": True},
    {"layer": 2, "kind": "Reuse2", "compress_ratio": 2, "kv_source": False,
     "index_source": False, "candidate_source": False, "engram": False},
    {"layer": 3, "kind": "Reindex2", "compress_ratio": 2, "kv_source": False,
     "index_source": True, "candidate_source": False, "engram": False},
    {"layer": 4, "kind": "Full1+Candidates", "compress_ratio": 1, "kv_source": True,
     "index_source": True, "candidate_source": True, "engram": True},
    {"layer": 5, "kind": "Reuse1", "compress_ratio": 1, "kv_source": False,
     "index_source": False, "candidate_source": False, "engram": False},
    {"layer": 6, "kind": "Reindex1", "compress_ratio": 1, "kv_source": False,
     "index_source": True, "candidate_source": False, "engram": False},
    {"layer": 7, "kind": "Reuse1", "compress_ratio": 1, "kv_source": False,
     "index_source": False, "candidate_source": False, "engram": False},
]

WIN = CFG["window_size"]
DIM = CFG["dim"]
HEADS = CFG["n_heads"]
HEAD_DIM = CFG["head_dim"]
ROPE = CFG["rope_head_dim"]
HC = CFG["hc_mult"]
HC_DIM = HC * DIM
MIX_HC = (2 + HC) * HC
O_GROUPS = CFG["o_groups"]
O_LORA = CFG["o_lora_rank"]
IDX_HEADS = CFG["index_n_heads"]
IDX_DIM = CFG["index_head_dim"]
IDX_TOPK = CFG["index_topk"]
NGRAM = CFG["engram_max_ngram_size"]
ENG_HEADS = CFG["engram_n_heads"]
ENG_DIM = CFG["engram_head_dim"]
N_HASH_COLS = (NGRAM - 1) * ENG_HEADS
IN_PER_GROUP = HEADS * HEAD_DIM // O_GROUPS


def max_comp(ratio: int) -> int:
    return CFG["max_seq_len"] // ratio if ratio > 0 else 0


# --------------------------------------------------------------------------------------
# Token map / Engram layout (official inference_engram.py semantics).
# --------------------------------------------------------------------------------------
SPECIALS = ["<bos>", "<eos>", "<pad>"]
WORDS = ["café", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta", "iota",
         "kappa", "lambda", "mu", "nu", "xi", "omicron", "pi", "rho", "sigma", "tau",
         "upsilon"]


def surface_text(token_id: int) -> str:
    if token_id < len(SPECIALS):
        return SPECIALS[token_id]
    j = token_id - len(SPECIALS)
    word = WORDS[j % len(WORDS)]
    variant = j // len(WORDS)
    if variant == 0:
        return word
    if variant == 1:
        return word.upper()
    if variant == 2:
        return "  " + word + "\t"
    return " " + WORDS[0].upper() + " "


def normalize_surface(text: str) -> str:
    """NFKC, NFD, strip accents, lowercase, collapse whitespace, strip (official normalizer
    sequence reduced to its stable core; see facts.engram.normalization)."""
    s = unicodedata.normalize("NFKC", text)
    s = unicodedata.normalize("NFD", s)
    s = "".join(ch for ch in s if not unicodedata.combining(ch))
    s = s.lower()
    s = re.sub(r"[ \t\r\n]+", " ", s)
    return s.strip()


def build_token_map() -> tuple[list[int], int]:
    key_to_new: dict[str, int] = {}
    lookup: list[int] = []
    for token_id in range(CFG["vocab_size"]):
        text = surface_text(token_id)
        normalized = normalize_surface(text)
        key = normalized if normalized else text
        new_id = key_to_new.get(key)
        if new_id is None:
            new_id = len(key_to_new)
            key_to_new[key] = new_id
        lookup.append(new_id)
    return lookup, len(key_to_new)


def is_prime(n: int) -> bool:
    if n < 2:
        return False
    if n % 2 == 0:
        return n == 2
    d = 3
    while d * d <= n:
        if n % d == 0:
            return False
        d += 2
    return True


def find_next_prime(start: int, seen: set[int]) -> int:
    candidate = start + 1
    while not is_prime(candidate) or candidate in seen:
        candidate += 1
    return candidate


def build_engram_primes() -> list[list[list[int]]]:
    primes: list[list[list[int]]] = []
    seen: set[int] = set()
    for _ in CFG["engram_layer_ids"]:
        per_ngram = []
        for _ in range(NGRAM - 1):
            sizes = []
            current = CFG["engram_vocab_size"] - 1
            for _ in range(ENG_HEADS):
                current = find_next_prime(current, seen)
                seen.add(current)
                sizes.append(current)
            per_ngram.append(sizes)
        primes.append(per_ngram)
    return primes


def build_engram_offsets(primes) -> list[list[int]]:
    flat = [[p for per_ngram in layer for p in per_ngram] for layer in primes]
    offsets = []
    for sizes in flat:
        row = [0]
        for value in sizes[:-1]:
            row.append(row[-1] + value)
        offsets.append(row)
    return offsets


def build_engram_multipliers(vocab_size: int) -> np.ndarray:
    max_long = int(np.iinfo(np.int64).max)
    bound = max(1, (max_long // int(vocab_size)) // 2)
    rows = []
    for layer_id in CFG["engram_layer_ids"]:
        generator = np.random.default_rng(10007 * layer_id)
        values = generator.integers(low=0, high=bound, size=(NGRAM,), dtype=np.int64)
        rows.append(values * 2 + 1)
    return np.stack(rows)


def build_engram_num_embeddings(primes, offsets) -> list[int]:
    rows = []
    for layer_primes, layer_offsets in zip(primes, offsets):
        flat_primes = [p for per_ngram in layer_primes for p in per_ngram]
        rows.append(int(layer_offsets[-1]) + int(flat_primes[-1]))
    return rows


def rotary_tables():
    half = ROPE // 2
    out = []
    for theta in (CFG["rope_theta"], CFG["compress_rope_theta"]):
        freqs = 1.0 / (theta ** (np.arange(0, ROPE, 2, dtype=np.float64) / ROPE))
        angles = np.outer(np.arange(CFG["max_seq_len"], dtype=np.float64), freqs)
        out.append(np.cos(angles).astype(np.float32))
        out.append(np.sin(angles).astype(np.float32))
    return out  # cos_swa, sin_swa, cos_comp, sin_comp


# --------------------------------------------------------------------------------------
# Deterministic weights.
# --------------------------------------------------------------------------------------
def weight_specs() -> dict[str, tuple[tuple[int, ...], str]]:
    specs: dict[str, tuple[tuple[int, ...], str]] = {}
    specs["embed"] = ((CFG["vocab_size"], DIM), "embed")
    specs["final_norm"] = ((DIM,), "ones")
    specs["head"] = ((DIM, CFG["vocab_size"]), "linear")
    for layer in LAYERS:
        i = layer["layer"]
        specs[f"L{i}.wq_a"] = ((DIM, CFG["q_lora_rank"]), "linear")
        specs[f"L{i}.q_norm"] = ((CFG["q_lora_rank"],), "ones")
        specs[f"L{i}.wq_b"] = ((CFG["q_lora_rank"], HEADS * HEAD_DIM), "linear")
        specs[f"L{i}.wkv"] = ((DIM, HEAD_DIM), "linear")
        specs[f"L{i}.kv_norm"] = ((HEAD_DIM,), "ones")
        specs[f"L{i}.wo_a"] = ((O_GROUPS, IN_PER_GROUP, O_LORA), "linear")
        specs[f"L{i}.wo_b"] = ((O_GROUPS * O_LORA, DIM), "linear")
        specs[f"L{i}.attn_sink"] = ((HEADS,), "sink")
        specs[f"L{i}.attn_norm"] = ((DIM,), "ones")
        specs[f"L{i}.ffn_norm"] = ((DIM,), "ones")
        specs[f"L{i}.hc_attn_fn"] = ((HC_DIM, MIX_HC), "hc_fn")
        specs[f"L{i}.hc_attn_base"] = ((MIX_HC,), "zeros")
        specs[f"L{i}.hc_attn_scale"] = ((3,), "ones")
        specs[f"L{i}.hc_ffn_fn"] = ((HC_DIM, MIX_HC), "hc_fn")
        specs[f"L{i}.hc_ffn_base"] = ((MIX_HC,), "zeros")
        specs[f"L{i}.hc_ffn_scale"] = ((3,), "ones")
        specs[f"L{i}.gate_w"] = ((DIM, CFG["n_routed_experts"]), "linear")
        specs[f"L{i}.gate_b"] = ((CFG["n_routed_experts"],), "gate_bias")
        for e in range(CFG["n_routed_experts"]):
            specs[f"L{i}.moe.e{e}.w1"] = ((DIM, CFG["moe_inter_dim"]), "expert")
            specs[f"L{i}.moe.e{e}.w3"] = ((DIM, CFG["moe_inter_dim"]), "expert")
            specs[f"L{i}.moe.e{e}.w2"] = ((CFG["moe_inter_dim"], DIM), "expert")
        specs[f"L{i}.moe.shared.w1"] = ((DIM, CFG["moe_inter_dim"]), "expert")
        specs[f"L{i}.moe.shared.w3"] = ((DIM, CFG["moe_inter_dim"]), "expert")
        specs[f"L{i}.moe.shared.w2"] = ((CFG["moe_inter_dim"], DIM), "expert")
        if layer["kv_source"]:
            specs[f"L{i}.comp.wkv"] = ((DIM, HEAD_DIM), "linear")
            if layer["compress_ratio"] > 1:
                specs[f"L{i}.comp.wgate"] = ((DIM, HEAD_DIM), "linear")
            specs[f"L{i}.comp.norm"] = ((HEAD_DIM,), "ones")
        if layer["index_source"]:
            specs[f"L{i}.idx.wq_b"] = ((CFG["q_lora_rank"], IDX_HEADS * IDX_DIM), "linear")
            specs[f"L{i}.idx.weights"] = ((DIM, IDX_HEADS), "linear")
            if layer["kv_source"]:
                specs[f"L{i}.idx.wk"] = ((HEAD_DIM, IDX_DIM), "linear")
                specs[f"L{i}.idx.k_norm"] = ((IDX_DIM,), "ones")
    for layer_id in CFG["engram_layer_ids"]:
        specs[f"engram.L{layer_id}.wkv"] = (
            (N_HASH_COLS * ENG_DIM, DIM * (HC + 1)), "linear")
        specs[f"engram.L{layer_id}.q_weight"] = ((HC, DIM), "ones")
        specs[f"engram.L{layer_id}.k_weight"] = ((HC, DIM), "ones")
    return specs


def build_fixed_arrays(specs) -> dict[str, np.ndarray]:
    token_map, vocab_size = build_token_map()
    primes = build_engram_primes()
    offsets = build_engram_offsets(primes)
    num_embeddings = build_engram_num_embeddings(primes, offsets)
    multipliers = build_engram_multipliers(vocab_size)
    cos_swa, sin_swa, cos_comp, sin_comp = rotary_tables()
    fixed = {
        "token_map": np.asarray(token_map, np.int64),
        "engram.multipliers": multipliers,
        "engram.primes": np.asarray(primes, np.int64),
        "engram.offsets": np.asarray(offsets, np.int64),
        "engram.num_embeddings": np.asarray(num_embeddings, np.int64),
        "freqs.cos_swa": cos_swa,
        "freqs.sin_swa": sin_swa,
        "freqs.cos_comp": cos_comp,
        "freqs.sin_comp": sin_comp,
    }
    for idx, layer_id in enumerate(CFG["engram_layer_ids"]):
        name = f"engram.L{layer_id}.table"
        rows = num_embeddings[idx]
        specs[name] = ((rows, ENG_DIM), "table")
        rng = np.random.default_rng([SEED, zlib.crc32(name.encode())])
        fixed[name] = rng.uniform(-0.05, 0.05, size=(rows, ENG_DIM)).astype(np.float32)
    return fixed


class WeightStore:
    def __init__(self, specs, fixed):
        self.specs = specs
        self.fixed = fixed
        self.arrays: dict[str, np.ndarray] = {}

    def get(self, name: str) -> np.ndarray:
        if name in self.arrays:
            return self.arrays[name]
        if name in self.fixed:
            arr = np.asarray(self.fixed[name])
        else:
            shape, kind = self.specs[name]
            rng = np.random.default_rng([SEED, zlib.crc32(name.encode())])
            if kind == "ones":
                arr = np.ones(shape, np.float32)
            elif kind == "zeros":
                arr = np.zeros(shape, np.float32)
            elif kind == "embed":
                arr = rng.uniform(-0.5, 0.5, size=shape).astype(np.float32)
            elif kind == "table":
                arr = rng.uniform(-0.05, 0.05, size=shape).astype(np.float32)
            elif kind == "sink":
                arr = rng.uniform(-0.5, 0.5, size=shape).astype(np.float32)
            elif kind == "gate_bias":
                arr = rng.uniform(-0.05, 0.05, size=shape).astype(np.float32)
            elif kind == "hc_fn":
                bound = (1.0 / math.sqrt(float(shape[0]))) * 0.25
                arr = rng.uniform(-bound, bound, size=shape).astype(np.float32)
            elif kind in ("expert", "linear"):
                bound = 1.0 / math.sqrt(float(shape[0]))
                arr = rng.uniform(-bound, bound, size=shape).astype(np.float32)
            else:  # pragma: no cover
                raise ValueError(f"unknown init kind {kind!r} for {name}")
        self.arrays[name] = np.ascontiguousarray(arr)
        return self.arrays[name]


# --------------------------------------------------------------------------------------
# ONNX builder.
# --------------------------------------------------------------------------------------
def np_tensor(arr, name):
    return numpy_helper.from_array(np.asarray(arr), name)


class Builder:
    def __init__(self, name: str, store: WeightStore, parallel: str = "none"):
        self.name = name
        self.store = store
        self.nodes = []
        self.inits = []
        self.inputs = []
        self.outputs = []
        self._n = 0
        self._winit: dict[str, str] = {}
        self._const_cache: dict[tuple, str] = {}
        self.parallel_ports = {}
        self.tensor_parallel = parallel in ("tp", "tp-ep")
        self.expert_parallel = parallel in ("ep", "tp-ep")
        self.parallel = self.tensor_parallel or self.expert_parallel
        self.parallel_phases = []

    def uniq(self, hint: str) -> str:
        self._n += 1
        return f"{hint}_{self._n}"

    def w(self, name: str) -> str:
        if name in self._winit:
            return self._winit[name]
        arr = self.store.get(name)
        self.inits.append(np_tensor(arr, name))
        self._winit[name] = name
        return name

    def rank_weight(self, name: str, axis: int, rank: int | None) -> str:
        if rank is None:
            return self.w(name)
        array = self.store.get(name)
        extent = array.shape[axis]
        if extent % 2 or rank not in (0, 1):
            raise ValueError(f"invalid two-rank slice for {name}")
        shard = f"{name}.rank{rank}"
        if shard not in self._winit:
            offset = rank * (extent // 2)
            selection = [slice(None)] * array.ndim
            selection[axis] = slice(offset, offset + extent // 2)
            self.inits.append(np_tensor(np.ascontiguousarray(array[tuple(selection)]), shard))
            self._winit[shard] = shard
        return shard

    def note_parallel_port(self, name, dtype, shape):
        if not self.parallel:
            return
        port = (dtype, tuple(shape))
        if self.parallel_ports.setdefault(name, port) != port:
            raise ValueError(f"incompatible parallel port {name}")

    def rank_sum(self, layer: int, phase: str, shape, emit):
        """Record the physical branches and the Add they replace at deployment."""
        branches = []
        values = []
        for rank in (0, 1):
            begin = len(self.nodes)
            outputs = emit(rank)
            self.note_parallel_port(outputs[0], TensorProto.FLOAT, shape)
            values.append(outputs)
            branches.append({"rank": rank, "nodes": [node.name for node in self.nodes[begin:]]})
        reduced = self.add(values[0][0], values[1][0])
        self.note_parallel_port(reduced, TensorProto.FLOAT, shape)
        self.parallel_phases.append({"layer": layer, "phase": phase, "ranks": branches,
                                     "sum_node": self.nodes[-1].name})
        return reduced, values

    def const(self, arr) -> str:
        a = np.asarray(arr)
        if a.dtype.kind == "f":
            a = a.astype(np.float32)
        elif a.dtype.kind in "iu":
            a = a.astype(np.int64)
        key = (a.dtype.str, a.shape, a.tobytes())
        if key in self._const_cache:
            return self._const_cache[key]
        name = self.uniq("const")
        self.inits.append(np_tensor(a, name))
        self._const_cache[key] = name
        return name

    def i64(self, value) -> str:
        return self.const(np.asarray(value, dtype=np.int64))

    def f32(self, value) -> str:
        return self.const(np.asarray(value, dtype=np.float32))

    def op(self, op_type: str, inputs, n_out: int = 1, **attrs):
        outs = [self.uniq(op_type.lower()) for _ in range(n_out)]
        node = helper.make_node(op_type, list(inputs), outs, **attrs)
        node.name = self.uniq(op_type)
        self.nodes.append(node)
        return outs[0] if n_out == 1 else outs

    def add_input(self, name, dtype, shape):
        self.inputs.append(helper.make_tensor_value_info(name, dtype, shape))

    def add_output(self, name, dtype, shape):
        self.outputs.append(helper.make_tensor_value_info(name, dtype, shape))

    # elementwise ------------------------------------------------------------------
    def add(self, a, b):
        return self.op("Add", [a, b])

    def sub(self, a, b):
        return self.op("Sub", [a, b])

    def mul(self, a, b):
        return self.op("Mul", [a, b])

    def div(self, a, b):
        return self.op("Div", [a, b])

    def neg(self, a):
        return self.op("Neg", [a])

    def max_(self, a, b):
        return self.op("Max", [a, b])

    def min_(self, a, b):
        return self.op("Min", [a, b])

    def sqrt(self, a):
        return self.op("Sqrt", [a])

    def reciprocal(self, a):
        return self.op("Reciprocal", [a])

    def sigmoid(self, a):
        return self.op("Sigmoid", [a])

    def softmax(self, a, axis):
        return self.op("Softmax", [a], axis=axis)

    def relu(self, a):
        return self.op("Relu", [a])

    def softplus(self, a):
        return self.op("Softplus", [a])

    def abs_(self, a):
        return self.op("Abs", [a])

    def cast(self, a, to):
        return self.op("Cast", [a], to=to)

    def reshape(self, x, *dims):
        return self.op("Reshape", [x, self.dims(*dims)])

    def transpose(self, x, perm):
        return self.op("Transpose", [x], perm=list(perm))

    def reshape_to(self, x, shape_tensor):
        return self.op("Reshape", [x, shape_tensor])

    def dims(self, *items) -> str:
        parts = []
        for item in items:
            if isinstance(item, (int, np.integer)):
                parts.append(self.i64(np.array([int(item)])))
            elif isinstance(item, str):
                parts.append(self.reshape(item, 1))
            else:
                raise TypeError(f"unsupported dim spec {item!r}")
        return parts[0] if len(parts) == 1 else self.op("Concat", parts, axis=0)

    def shape_of(self, x):
        return self.op("Shape", [x])

    def dim_of(self, x, axis: int):
        return self.op("Gather", [self.shape_of(x), self.i64(np.array([axis]))], axis=0)

    def s0(self, x):
        return self.op("Reshape", [x, self.const(np.array([], dtype=np.int64))])

    def range_(self, start, limit, delta):
        return self.op("Range", [self.s0(start), self.s0(limit), self.s0(delta)])

    def concat(self, values, axis: int):
        return self.op("Concat", list(values), axis=axis)

    def slice_(self, x, starts, ends, axes=None, steps=None):
        def ax(v):
            if isinstance(v, (int, np.integer)):
                return self.i64(np.array([int(v)]))
            if isinstance(v, (list, tuple, np.ndarray)):
                return self.i64(np.asarray(v, dtype=np.int64))
            return self.reshape(v, 1)
        ins = [x, ax(starts), ax(ends)]
        if axes is not None:
            ins.append(ax(axes))
        if steps is not None:
            ins.append(ax(steps))
        return self.op("Slice", ins)

    def gather(self, data, indices, axis=0):
        return self.op("Gather", [data, indices], axis=axis)

    def gather_elements(self, data, indices, axis):
        return self.op("GatherElements", [data, indices], axis=axis)

    def unsqueeze(self, x, axes):
        return self.op("Unsqueeze", [x, self.i64(np.asarray(axes, dtype=np.int64))])

    def squeeze(self, x, axes):
        return self.op("Squeeze", [x, self.i64(np.asarray(axes, dtype=np.int64))])

    def expand(self, x, dims_tensor):
        return self.op("Expand", [x, dims_tensor])

    def where(self, cond, a, b):
        return self.op("Where", [cond, a, b])

    def less(self, a, b):
        return self.op("Less", [a, b])

    def less_equal(self, a, b):
        return self.op("LessOrEqual", [a, b])

    def greater(self, a, b):
        return self.op("Greater", [a, b])

    def greater_equal(self, a, b):
        return self.op("GreaterOrEqual", [a, b])

    def equal(self, a, b):
        return self.op("Equal", [a, b])

    def logical_and(self, a, b):
        return self.op("And", [a, b])

    def logical_or(self, a, b):
        return self.op("Or", [a, b])

    def logical_not(self, a):
        return self.op("Not", [a])

    def mod(self, a, b):
        return self.op("Mod", [a, b], fmod=0)

    def bitwise_xor(self, a, b):
        return self.op("BitwiseXor", [a, b])

    def argmax(self, x, axis):
        return self.op("ArgMax", [x], axis=axis, keepdims=0, select_last_index=0)

    def matmul(self, a, b):
        return self.op("MatMul", [a, b])

    def reduce_mean(self, x, axes, keepdims=1):
        return self.op("ReduceMean", [x, self.i64(np.asarray(axes, dtype=np.int64))],
                       keepdims=keepdims)

    def reduce_sum(self, x, axes, keepdims=1):
        return self.op("ReduceSum", [x, self.i64(np.asarray(axes, dtype=np.int64))],
                       keepdims=keepdims)

    def reduce_max(self, x, axes, keepdims=1):
        return self.op("ReduceMax", [x, self.i64(np.asarray(axes, dtype=np.int64))],
                       keepdims=keepdims)

    def constant_of_shape(self, dims_tensor, value: float):
        return self.op("ConstantOfShape", [dims_tensor],
                       value=np_tensor(np.asarray([value], dtype=np.float32), "v"))

    def linear(self, x, weight_name):
        return self.matmul(x, self.w(weight_name))

    def rmsnorm(self, x, weight_name, eps=None):
        """Official RMSNorm: weight * (x * rsqrt(mean(x^2) + eps)), FP32."""
        if eps is None:
            eps = CFG["norm_eps"]
        squared = self.mul(x, x)
        mean_sq = self.reduce_mean(squared, [-1])
        denom = self.add(mean_sq, self.f32(np.array([eps], dtype=np.float32)))
        rstd = self.reciprocal(self.sqrt(denom))
        return self.mul(self.mul(x, rstd), self.w(weight_name))

    # frozen tie rule --------------------------------------------------------------
    def topk_ranked(self, scores, n_cols: int, k_expr):
        """Frozen deterministic top-k by rank (official topk().indices.sort() semantics).

        rank[p] = #{q: score_q > score_p} + #{q < p: score_q == score_p}; the lowest
        position wins every score tie (same rule as ArgMax select_last_index=0). The
        selected positions are then emitted in ascending position order, padded with -1
        up to IDX_TOPK columns (official pads a dynamic-width result; the fixture uses
        the fixed canonical width).
        """
        col = self.range_(self.i64(np.array([0], np.int64)),
                          self.i64(np.array([n_cols], np.int64)),
                          self.i64(np.array([1], np.int64)))  # [n_cols]
        # tensor layout [1,S,p,q]; reduce over q (axis 3) to get per-position counts
        q_ids = self.unsqueeze(self.unsqueeze(self.unsqueeze(col, [0]), [0]), [2])
        p_ids = self.unsqueeze(self.unsqueeze(self.unsqueeze(col, [0]), [0]), [3])
        sc_p = self.unsqueeze(scores, [3])  # p on axis 2
        sc_q = self.unsqueeze(scores, [2])  # q on axis 3
        greater = self.reduce_sum(self.cast(self.greater(sc_q, sc_p),
                                            TensorProto.INT64), [3], keepdims=0)
        eq = self.equal(sc_q, sc_p)
        lower = self.less(q_ids, p_ids)  # lower[p,q] = q < p
        tie = self.reduce_sum(self.cast(self.logical_and(eq, lower),
                                        TensorProto.INT64), [3], keepdims=0)
        rank = self.add(greater, tie)  # [1,S,n_cols]
        selected = self.less(rank, self.reshape(k_expr, 1))  # [1,S,n_cols]
        # output column index of each selected position = number of selected positions
        # strictly before it
        sel_q = self.unsqueeze(selected, [2])  # q on axis 3
        count = self.reduce_sum(self.cast(self.logical_and(sel_q, lower),
                                          TensorProto.INT64), [3], keepdims=0)
        p_b = self.reshape(p_ids, 1, 1, n_cols)
        p_exp = self.expand(p_b, self.dims(1, self.dim_of(scores, 1), n_cols))
        columns = []
        for j in range(IDX_TOPK):
            hit = self.logical_and(selected,
                                   self.equal(count, self.i64(np.array([j], np.int64))))
            cand = self.where(hit, p_exp, self.i64(np.array([-1], np.int64)))
            columns.append(self.unsqueeze(
                self.reduce_max(cand, [-1], keepdims=0), [2]))
        stacked = self.concat(columns, axis=2)  # [1,S,IDX_TOPK]
        return stacked

# --------------------------------------------------------------------------------------
# Graph fragments.
# --------------------------------------------------------------------------------------
def apply_rope(b: Builder, x, cos_tab, sin_tab, positions, *, tail_dims, nope_dim,
               cos_dims, inverse=False):
    """Rotate the trailing rope_head_dim dims of x (official apply_rotary_emb)."""
    tail = b.slice_(x, nope_dim, nope_dim + ROPE, axes=[-1])
    tail_rank = b.reshape(tail, *tail_dims)  # [..., rope/2, 2]
    even_dims = tail_dims[:-1]
    even = b.reshape(b.slice_(tail_rank, 0, 1, axes=[-1]), *even_dims)
    odd = b.reshape(b.slice_(tail_rank, 1, 2, axes=[-1]), *even_dims)
    cos = b.reshape(b.gather(cos_tab, positions, axis=0), *cos_dims)
    sin = b.reshape(b.gather(sin_tab, positions, axis=0), *cos_dims)
    if inverse:
        sin = b.neg(sin)
    out_even = b.sub(b.mul(even, cos), b.mul(odd, sin))
    out_odd = b.add(b.mul(even, sin), b.mul(odd, cos))
    stitched = b.concat([b.unsqueeze(out_even, [-1]), b.unsqueeze(out_odd, [-1])],
                        axis=-1)
    out_tail = b.reshape(stitched, *(list(even_dims[:-1]) + [ROPE]))
    if nope_dim == 0:
        return out_tail
    nope = b.slice_(x, 0, nope_dim, axes=[-1])
    return b.concat([nope, out_tail], axis=-1)


def build_engram_hashes(b: Builder, layer_ids):
    """Return a callable computing ({layer: hash_ids}, tail_next) given (ids, tail, start)."""
    token_map = b.w("token_map")
    multipliers = b.w("engram.multipliers")
    primes = b.w("engram.primes")
    offsets = b.w("engram.offsets")
    pad_compressed = int(build_token_map()[0][CFG["engram_pad_id"]])

    def compute(input_ids, tail, start_pos):
        seq = b.dim_of(input_ids, 1)
        compressed = b.gather(token_map, input_ids, axis=0)  # [1,S]
        combined = b.concat([tail, compressed], axis=1)  # [1,3+S]
        flat = b.reshape(combined, -1)  # [3+S]
        t = b.range_(b.i64(np.array([0], np.int64)), seq,
                     b.i64(np.array([1], np.int64)))
        qpos = b.add(start_pos, t)
        results = {}
        for layer_id in layer_ids:
            layer_pos = CFG["engram_layer_ids"].index(layer_id)
            mult_row = b.reshape_to(
                b.gather(multipliers, b.i64(np.array([layer_pos], np.int64)), axis=0),
                b.dims(1, NGRAM))  # [1,4]
            layer_primes = b.gather(primes, b.i64(np.array([layer_pos], np.int64)), axis=0)
            layer_offsets = b.reshape(
                b.gather(offsets, b.i64(np.array([layer_pos], np.int64)), axis=0), -1)
            rolling = None
            ngram_hashes = []
            for shift in range(NGRAM):
                idx = b.add(b.i64(np.array([NGRAM - 1], np.int64)),
                            b.sub(t, b.i64(np.array([shift], np.int64))))
                src = b.gather(flat, idx, axis=0)  # [S]
                blocked = b.less(qpos, b.i64(np.array([shift], np.int64)))
                token = b.where(blocked, b.i64(np.array([pad_compressed], np.int64)), src)
                mult = b.reshape(
                    b.gather(mult_row, b.i64(np.array([shift], np.int64)), axis=1), -1)
                prod = b.mul(token, mult)  # [S]
                rolling = prod if rolling is None else b.bitwise_xor(rolling, prod)
                if shift == 0:
                    continue
                prime_row = b.reshape(
                    b.slice_(layer_primes, shift - 1, shift, axes=[1]), -1)  # [2]
                ngram_hashes.append(b.mod(b.unsqueeze(rolling, [-1]), prime_row))  # [S,2]
            hashes = b.concat(ngram_hashes, axis=-1)  # [S,6]
            hashes = b.add(hashes, layer_offsets)  # broadcast [6]
            results[layer_id] = b.unsqueeze(hashes, [0])  # [1,S,6]
        new_tail = b.slice_(combined, seq, b.add(seq, b.i64(np.array([NGRAM - 1],
                                                                  np.int64))), axes=[1])
        return results, new_tail

    return compute


def build_engram_apply(b: Builder, layer_id: int, h, hash_ids):
    table = b.w(f"engram.L{layer_id}.table")
    emb = b.gather(table, hash_ids, axis=0)  # [1,S,6,8]
    seq = b.dim_of(hash_ids, 1)
    flat = b.reshape(emb, 1, seq, N_HASH_COLS * ENG_DIM)
    kv = b.linear(flat, f"engram.L{layer_id}.wkv")  # [1,S,320]
    key = b.reshape(b.slice_(kv, 0, HC * DIM, axes=[-1]), 1, seq, HC, DIM)
    value = b.slice_(kv, HC * DIM, (HC + 1) * DIM, axes=[-1])  # [1,S,64]
    weight = b.mul(b.w(f"engram.L{layer_id}.q_weight"),
                   b.w(f"engram.L{layer_id}.k_weight"))  # [4,64]
    eps = CFG["norm_eps"]
    h_sq = b.reduce_mean(b.mul(h, h), [-1], keepdims=0)  # [1,S,4]
    k_sq = b.reduce_mean(b.mul(key, key), [-1], keepdims=0)  # [1,S,4]
    rstd_h = b.reciprocal(b.sqrt(b.add(h_sq, b.f32(np.array([eps], np.float32)))))
    rstd_k = b.reciprocal(b.sqrt(b.add(k_sq, b.f32(np.array([eps], np.float32)))))
    weight4 = b.reshape(weight, 1, 1, HC, DIM)
    dot = b.reduce_sum(b.mul(b.mul(h, weight4), key), [-1], keepdims=0)  # [1,S,4]
    dot = b.mul(b.mul(dot, rstd_h), rstd_k)
    dot = b.mul(dot, b.f32(np.array([DIM ** -0.5], np.float32)))
    magnitude = b.sqrt(b.max_(b.abs_(dot), b.f32(np.array([1e-6], np.float32))))
    signed = b.where(b.greater_equal(dot, b.f32(np.array([0.0], np.float32))),
                     magnitude, b.neg(magnitude))
    gate = b.sigmoid(signed)
    out = b.add(h, b.mul(b.unsqueeze(gate, [-1]), b.unsqueeze(value, [2])))
    return out, gate


def build_hc_mixes(b: Builder, layer: dict, x, tag: str):
    i = layer["layer"]
    seq = b.dim_of(x, 1)
    flat = b.reshape(x, 1, seq, HC_DIM)
    mean_sq = b.reduce_mean(b.mul(flat, flat), [-1])  # [1,S,1]
    rstd = b.reciprocal(b.sqrt(b.add(mean_sq, b.f32(np.array([CFG["hc_eps"]],
                                                              np.float32)))))
    mixes = b.mul(b.reshape(b.linear(b.reshape(flat, -1, HC_DIM),
                                     f"L{i}.hc_{tag}_fn"), 1, seq, MIX_HC), rstd)
    scale = b.w(f"L{i}.hc_{tag}_scale")
    base = b.w(f"L{i}.hc_{tag}_base")

    def part(start, size, scale_index):
        chunk = b.slice_(mixes, start, start + size, axes=[-1])
        s = b.reshape(b.slice_(scale, scale_index, scale_index + 1, axes=[0]), 1)
        bias = b.reshape(b.slice_(base, start, start + size, axes=[0]), 1, 1, size)
        return b.add(b.mul(chunk, s), bias)

    pre = b.sigmoid(part(0, HC, 0))
    post = b.sigmoid(part(HC, HC, 1))
    comb_logits = b.reshape(part(2 * HC, HC * HC, 2), 1, seq, HC, HC)
    matrix = b.softmax(comb_logits, axis=-1)
    for _ in range(CFG["hc_sinkhorn_iters"]):
        matrix = b.div(matrix, b.reduce_sum(matrix, [2], keepdims=1))
        matrix = b.div(matrix, b.reduce_sum(matrix, [3], keepdims=1))
    b.note_parallel_port(x, TensorProto.FLOAT, [1, "seq", HC, DIM])
    b.note_parallel_port(pre, TensorProto.FLOAT, [1, "seq", HC])
    b.note_parallel_port(post, TensorProto.FLOAT, [1, "seq", HC])
    b.note_parallel_port(matrix, TensorProto.FLOAT, [1, "seq", HC, HC])
    return pre, post, matrix


def hc_pre(b: Builder, x, pre_mix):
    return b.reduce_sum(b.mul(b.unsqueeze(pre_mix, [-1]), x), [2], keepdims=0)


def hc_post(b: Builder, x, residual, post, comb):
    head = b.mul(b.unsqueeze(post, [-1]), b.unsqueeze(x, [2]))
    mixed = b.reduce_sum(b.mul(b.unsqueeze(comb, [-1]), b.unsqueeze(residual, [2])),
                         [2], keepdims=0)
    return b.add(head, mixed)


# --------------------------------------------------------------------------------------
# Compressor / indexer / attention.
# --------------------------------------------------------------------------------------
def build_compressor(b: Builder, layer: dict, x, start_pos, compress_len, kv_state,
                     score_state, compress_kv, index_k):
    """Official Compressor.forward + index-K append. Returns latent, group positions,
    successor buffers/len (and the tail states for ratio > 1)."""
    i = layer["layer"]
    ratio = layer["compress_ratio"]
    capacity = max_comp(ratio)
    x2 = b.reshape(x, -1, DIM)
    kv_new_tokens = b.linear(x2, f"L{i}.comp.wkv")  # [S,16]
    seq = b.dim_of(x, 1)
    state = {}
    if ratio == 1:
        latent = b.rmsnorm(kv_new_tokens, f"L{i}.comp.norm")  # [S,16]
        group_positions = b.range_(
            start_pos, b.add(start_pos, seq), b.i64(np.array([1], np.int64)))
        compress_len_next = b.add(start_pos, seq)
        kv_new = b.unsqueeze(latent, [0])  # [1,S,16]
    else:
        score_new_tokens = b.linear(x2, f"L{i}.comp.wgate")
        pending = b.mod(start_pos, b.i64(np.array([ratio], np.int64)))
        total = b.add(start_pos, seq)
        groups = b.div(total, b.i64(np.array([ratio], np.int64)))
        g_new = b.sub(groups, compress_len)
        kv_hist = b.reshape(kv_state, ratio, HEAD_DIM)
        score_hist = b.reshape(score_state, ratio, HEAD_DIM)
        kv_buf = b.concat([kv_hist, kv_new_tokens], axis=0)  # [ratio+S,16]
        score_buf = b.concat([score_hist, score_new_tokens], axis=0)
        g_idx = np.arange(capacity, dtype=np.int64)[:, None]
        r_idx = np.arange(ratio, dtype=np.int64)[None, :]
        p = b.const(g_idx * ratio + r_idx)  # [Gmax,ratio]
        idx_state = b.add(b.sub(p, start_pos), pending)
        idx_new = b.add(b.i64(np.array([ratio], np.int64)), b.sub(p, start_pos))
        gather_idx = b.where(b.less(p, start_pos), idx_state, idx_new)
        limit = b.sub(b.add(b.i64(np.array([ratio], np.int64)), seq),
                      b.i64(np.array([1], np.int64)))
        gather_idx = b.min_(b.max_(gather_idx, b.i64(np.array([0], np.int64))), limit)
        kv_g = b.gather(kv_buf, gather_idx, axis=0)  # [Gmax,ratio,16]
        score_g = b.gather(score_buf, gather_idx, axis=0)
        valid = b.less(p, total)  # [Gmax,ratio]
        masked = b.where(b.unsqueeze(valid, [-1]), score_g,
                         b.f32(np.array([-1e30], np.float32)))
        weights = b.softmax(masked, axis=1)  # [Gmax,ratio,16]
        pooled = b.reduce_sum(b.mul(weights, kv_g), [1], keepdims=0)  # [Gmax,16]
        selected = b.slice_(pooled, compress_len, groups, axes=[0])  # [G_new,16]
        latent = b.rmsnorm(selected, f"L{i}.comp.norm")
        group_start = b.sub(start_pos, pending)
        group_positions = b.range_(
            group_start,
            b.add(group_start, b.mul(g_new, b.i64(np.array([ratio], np.int64)))),
            b.i64(np.array([ratio], np.int64)))
        compress_len_next = groups
        kv_new = b.unsqueeze(latent, [0])
        # pending tail of an incomplete group, carried across decode steps
        p_rem = b.add(b.mul(groups, b.i64(np.array([ratio], np.int64))),
                      b.i64(np.arange(ratio, dtype=np.int64)))
        rem_state = b.add(b.sub(p_rem, start_pos), pending)
        rem_new = b.add(b.i64(np.array([ratio], np.int64)), b.sub(p_rem, start_pos))
        rem_idx = b.where(b.less(p_rem, start_pos), rem_state, rem_new)
        rem_idx = b.min_(b.max_(rem_idx, b.i64(np.array([0], np.int64))), limit)
        rem_valid = b.unsqueeze(b.less(p_rem, total), [-1])
        state["kv_state_next"] = b.unsqueeze(
            b.where(rem_valid, b.gather(kv_buf, rem_idx, axis=0),
                    b.f32(np.array([0.0], np.float32))), [0])
        state["score_state_next"] = b.unsqueeze(
            b.where(rem_valid, b.gather(score_buf, rem_idx, axis=0),
                    b.f32(np.array([-1e30], np.float32))), [0])
    # official Attention._compress_kv rotates the pre-RoPE latent at the group positions
    # before appending it to the compressed-KV cache
    latent_rot = apply_rope(b, latent, b.w("freqs.cos_comp"), b.w("freqs.sin_comp"),
                            group_positions, tail_dims=[-1, ROPE // 2, 2],
                            nope_dim=HEAD_DIM - ROPE, cos_dims=[-1, ROPE // 2])
    kv_new_rot = b.unsqueeze(latent_rot, [0])
    # append latents to the compressed-KV cache
    old_valid = b.slice_(b.reshape(compress_kv, capacity, HEAD_DIM), 0,
                         b.reshape(compress_len, 1), axes=[0])
    appended = b.concat([old_valid, b.reshape(kv_new_rot, -1, HEAD_DIM)], axis=0)
    total_len = b.add(compress_len, b.dim_of(kv_new, 1))
    pad_len = b.sub(b.i64(np.array([capacity], np.int64)), total_len)
    zeros = b.constant_of_shape(
        b.concat([pad_len, b.i64(np.array([HEAD_DIM], np.int64))], axis=0), 0.0)
    compress_kv_next = b.unsqueeze(b.concat([appended, zeros], axis=0), [0])
    # append index keys (owner only)
    k_new = b.rmsnorm(b.linear(latent, f"L{i}.idx.wk"), f"L{i}.idx.k_norm")
    k_new = apply_rope(b, k_new, b.w("freqs.cos_comp"), b.w("freqs.sin_comp"),
                       group_positions, tail_dims=[-1, ROPE // 2, 2], nope_dim=0,
                       cos_dims=[-1, ROPE // 2])
    old_k = b.slice_(b.reshape(index_k, capacity, IDX_DIM), 0,
                     b.reshape(compress_len, 1), axes=[0])
    appended_k = b.concat([old_k, b.reshape(k_new, -1, IDX_DIM)], axis=0)
    zeros_k = b.constant_of_shape(
        b.concat([pad_len, b.i64(np.array([IDX_DIM], np.int64))], axis=0), 0.0)
    index_k_next = b.unsqueeze(b.concat([appended_k, zeros_k], axis=0), [0])
    return {
        "latent": latent,
        "group_positions": group_positions,
        "compress_len_next": compress_len_next,
        "compress_kv_next": compress_kv_next,
        "index_k_next": index_k_next,
        **state,
    }


def build_candidate_blocks(b: Builder, masked_scores, compress_lens, total_len):
    """Official select_candidate_blocks with the frozen lowest-block-index tie rule."""
    block = CFG["candidate_block_size"]
    topk_blocks = CFG["candidate_topk_blocks"]
    capacity = CFG["max_seq_len"]
    n_blocks = capacity // block
    seq = b.dim_of(masked_scores, 0)
    reshaped = b.reshape(masked_scores, seq, n_blocks, block)
    block_scores = b.reduce_max(reshaped, [-1], keepdims=0)  # [S,16]
    block_ids = b.range_(b.i64(np.array([0], np.int64)),
                         b.i64(np.array([n_blocks], np.int64)),
                         b.i64(np.array([1], np.int64)))  # [16]
    last = b.div(b.sub(compress_lens, b.i64(np.array([1], np.int64))),
                 b.i64(np.array([block], np.int64)))  # [S]
    # floor division guard for the empty-history case (compress_lens == 0 -> -1)
    last = b.where(b.equal(compress_lens, b.i64(np.array([0], np.int64))),
                   b.i64(np.array([-1], np.int64)), last)
    pinned = b.where(b.equal(b.unsqueeze(block_ids, [0]), b.unsqueeze(last, [1])),
                     b.f32(np.array([np.inf], np.float32)), block_scores)
    mask = pinned
    pos_ids = b.unsqueeze(block_ids, [0])  # [1,16]
    keep = None
    for _ in range(topk_blocks):
        idx = b.argmax(mask, axis=-1)  # [S]
        value = b.gather_elements(mask, b.unsqueeze(idx, [1]), axis=1)  # [S,1]
        reachable = b.greater(value, b.f32(np.array([-np.inf], np.float32)))  # [S,1]
        selected_block = b.equal(b.unsqueeze(idx, [1]), pos_ids)  # [S,16]
        this_keep = b.logical_and(selected_block, reachable)  # [S,16]
        keep = this_keep if keep is None else b.logical_or(keep, this_keep)
        mask = b.where(selected_block, b.f32(np.array([-np.inf], np.float32)), mask)
    expanded = b.expand(b.unsqueeze(keep, [-1]), b.dims(seq, n_blocks, block))
    bitmap = b.reshape(expanded, seq, n_blocks * block)
    # official returns a mask with exactly the compressed-logit width (end_pos//ratio)
    col_ids_full = b.range_(b.i64(np.array([0], np.int64)),
                            b.i64(np.array([n_blocks * block], np.int64)),
                            b.i64(np.array([1], np.int64)))
    visible_cols = b.less(b.unsqueeze(col_ids_full, [0]),
                          b.reshape(total_len, 1, 1))  # broadcast scalar width
    bitmap = b.logical_and(bitmap, visible_cols)
    return b.unsqueeze(bitmap, [0])


def build_indexer(b: Builder, layer: dict, qr, x, start_pos, compress_len_next,
                  index_k, candidates_in):
    """Official Indexer.forward: index-Q/K scores, two-level selection, top-k."""
    i = layer["layer"]
    ratio = layer["compress_ratio"]
    capacity = max_comp(ratio)
    seq = b.dim_of(x, 1)
    scale = IDX_DIM ** -0.5
    if b.tensor_parallel:
        shared_positions = b.range_(start_pos, b.add(start_pos, seq),
                                    b.i64(np.array([1], np.int64)))

    def score(rank):
        heads = IDX_HEADS if rank is None else IDX_HEADS // 2
        q_base = b.reshape(qr, -1, CFG["q_lora_rank"])
        q = b.reshape(b.matmul(q_base, b.rank_weight(f"L{i}.idx.wq_b", 1, rank)),
                      -1, heads, IDX_DIM)
        positions = shared_positions if rank is not None else b.range_(
            start_pos, b.add(start_pos, seq), b.i64(np.array([1], np.int64)))
        q = apply_rope(b, q, b.w("freqs.cos_comp"), b.w("freqs.sin_comp"), positions,
                       tail_dims=[-1, heads, ROPE // 2, 2], nope_dim=0,
                       cos_dims=[-1, 1, ROPE // 2])
        k_flat = b.reshape(index_k, capacity, IDX_DIM)
        per_head = b.reduce_sum(b.mul(b.unsqueeze(q, [2]),
                                      b.reshape(k_flat, 1, 1, capacity, IDX_DIM)), [-1],
                                keepdims=0)
        per_head = b.relu(per_head)
        flat = b.reshape(x, -1, DIM)
        weight = b.matmul(flat, b.rank_weight(f"L{i}.idx.weights", 1, rank))
        # Each rank uses the scaling of the complete indexer.
        weight = b.mul(weight, b.f32(np.array([scale * IDX_HEADS ** -0.5], np.float32)))
        return (b.reduce_sum(b.mul(per_head, b.unsqueeze(weight, [-1])), [1], keepdims=0),)

    if b.tensor_parallel:
        b.note_parallel_port(x, TensorProto.FLOAT, [1, "seq", DIM])
        b.note_parallel_port(qr, TensorProto.FLOAT, ["seq", CFG["q_lora_rank"]])
        b.note_parallel_port(shared_positions, TensorProto.INT64, ["seq"])
        b.note_parallel_port(index_k, TensorProto.FLOAT, [1, capacity, IDX_DIM])
        scores, _ = b.rank_sum(i, "index-score", ["seq", capacity], score)
    else:
        scores = score(None)[0]
    # visibility: a compressed block is visible once the query has passed its last token
    tpos = b.range_(start_pos, b.add(start_pos, seq), b.i64(np.array([1], np.int64)))
    compress_lens = b.div(b.add(tpos, b.i64(np.array([1], np.int64))),
                          b.i64(np.array([ratio], np.int64)))  # [S]
    col_ids = b.range_(b.i64(np.array([0], np.int64)),
                       b.i64(np.array([capacity], np.int64)),
                       b.i64(np.array([1], np.int64)))
    visible = b.less(b.unsqueeze(col_ids, [0]), b.unsqueeze(compress_lens, [1]))
    neg_inf = b.f32(np.array([-np.inf], np.float32))
    masked = b.unsqueeze(b.where(visible, scores, neg_inf), [0])  # [1,S,capacity]
    candidates = None
    if layer["candidate_source"]:
        candidates = build_candidate_blocks(b, b.squeeze(masked, [0]), compress_lens,
                                            compress_len_next)
        masked_b = masked
    elif candidates_in is not None:
        masked_b = b.where(candidates_in, masked, neg_inf)
    else:
        masked_b = masked
    k_expr = b.min_(b.i64(np.array([IDX_TOPK], np.int64)),
                    b.reshape(compress_len_next, 1))
    out = b.topk_ranked(masked_b, capacity, k_expr)  # [1,S,3] sorted, -1 pads
    lens = b.unsqueeze(b.reshape(compress_lens, 1, seq), [2])  # [1,S,1]
    out = b.where(b.less(out, lens), out, b.i64(np.array([-1], np.int64)))
    return out, candidates


def build_attention(b: Builder, layer: dict, x, start_pos, state, shared):
    i = layer["layer"]
    ratio = layer["compress_ratio"]
    seq = b.dim_of(x, 1)
    x2 = b.reshape(x, -1, DIM)
    qr = b.rmsnorm(b.linear(x2, f"L{i}.wq_a"), f"L{i}.q_norm")  # [S,16]
    if not b.tensor_parallel:
        q = b.reshape(b.linear(qr, f"L{i}.wq_b"), -1, HEADS, HEAD_DIM)
    positions = b.range_(start_pos, b.add(start_pos, seq),
                         b.i64(np.array([1], np.int64)))
    if ratio:
        rope_cos, rope_sin = b.w("freqs.cos_comp"), b.w("freqs.sin_comp")
    else:
        rope_cos, rope_sin = b.w("freqs.cos_swa"), b.w("freqs.sin_swa")
    def rotate_query(query, heads):
        return apply_rope(b, query, rope_cos, rope_sin, positions,
                          tail_dims=[-1, heads, ROPE // 2, 2], nope_dim=HEAD_DIM - ROPE,
                          cos_dims=[-1, 1, ROPE // 2])

    if not b.tensor_parallel:
        q = rotate_query(q, HEADS)
    kv = b.rmsnorm(b.linear(x2, f"L{i}.wkv"), f"L{i}.kv_norm")
    kv = apply_rope(b, kv, rope_cos, rope_sin, positions,
                    tail_dims=[-1, ROPE // 2, 2], nope_dim=HEAD_DIM - ROPE,
                    cos_dims=[-1, ROPE // 2])
    kv_flat = b.reshape(kv, -1, HEAD_DIM)  # [S,16]
    window_ring = b.reshape(state["window_kv"], WIN, HEAD_DIM)
    candidate = b.concat([window_ring, kv_flat], axis=0)  # [4+S,16]
    cand_len = b.add(b.i64(np.array([WIN], np.int64)), seq)  # [1]
    last_pos = b.sub(b.add(start_pos, seq), b.i64(np.array([1], np.int64)))
    slot_ids = b.i64(np.arange(WIN, dtype=np.int64))
    ps = b.sub(last_pos, b.mod(b.sub(last_pos, slot_ids),
                               b.i64(np.array([WIN], np.int64))))
    # ring slot s holds position p_s; the candidate rows are [ring slots 0..3, chunk]
    ring_idx = b.where(b.less(ps, start_pos), b.mod(ps, b.i64(np.array([WIN], np.int64))),
                       b.add(b.i64(np.array([WIN], np.int64)), b.sub(ps, start_pos)))
    ring_idx = b.min_(b.max_(ring_idx, b.i64(np.array([0], np.int64))),
                      b.sub(cand_len, b.i64(np.array([1], np.int64))))
    ring_next = b.unsqueeze(b.gather(candidate, ring_idx, axis=0), [0])  # [1,4,16]
    cursor_next = b.add(start_pos, seq)
    # per-query window keys: logical positions ascending, valid-then-pad
    qpos = b.add(start_pos, b.range_(b.i64(np.array([0], np.int64)), seq,
                                     b.i64(np.array([1], np.int64))))  # [S]
    lo = b.max_(b.sub(qpos, b.i64(np.array([WIN - 1], np.int64))),
                b.i64(np.array([0], np.int64)))
    filled_limit = b.min_(start_pos, b.i64(np.array([WIN], np.int64)))
    key_rows, key_valids, pos_cols = [], [], []
    for e in range(WIN):
        pos = b.add(lo, b.i64(np.array([e], np.int64)))  # [S]
        # candidate rows: ring slot (pos % win) for old positions, chunk row otherwise
        cand_idx = b.where(b.less(pos, start_pos),
                           b.mod(pos, b.i64(np.array([WIN], np.int64))),
                           b.add(b.i64(np.array([WIN], np.int64)),
                                 b.sub(pos, start_pos)))
        cand_idx = b.min_(b.max_(cand_idx, b.i64(np.array([0], np.int64))),
                          b.sub(cand_len, b.i64(np.array([1], np.int64))))
        key_rows.append(b.gather(candidate, cand_idx, axis=0))  # [S,16]
        slot_mod = b.mod(pos, b.i64(np.array([WIN], np.int64)))
        filled = b.less(slot_mod, filled_limit)
        needs_fill = b.less(pos, start_pos)
        valid = b.logical_and(b.less_equal(pos, qpos),
                              b.logical_or(b.logical_not(needs_fill), filled))
        key_valids.append(valid)
        pos_cols.append(b.where(valid, pos, b.i64(np.array([-1], np.int64))))
    keys_window = b.concat([b.unsqueeze(r, [1]) for r in key_rows], axis=1)  # [S,4,16]
    valid_window = b.concat([b.unsqueeze(v, [1]) for v in key_valids], axis=1)  # [S,4]
    b.note_parallel_port(keys_window, TensorProto.FLOAT, ["seq", WIN, HEAD_DIM])
    b.note_parallel_port(valid_window, TensorProto.BOOL, ["seq", WIN])
    window_pos = b.concat([b.unsqueeze(c, [1]) for c in pos_cols], axis=1)  # [S,4]
    diag = {"window_pos": b.unsqueeze(window_pos, [0]), "window_cursor": cursor_next}
    if not b.tensor_parallel:
        diag["q_rope"] = b.reshape(q, 1, seq, HEADS, HEAD_DIM)
    diag["kv_rope"] = b.reshape(kv, 1, seq, HEAD_DIM)
    compress_idx = None
    candidates = None
    if ratio:
        if layer["kv_source"]:
            comp = build_compressor(b, layer, x, start_pos, state["compress_len"],
                                    state.get("kv_state"), state.get("score_state"),
                                    state["compress_kv"], state["index_k"])
            shared["compress_kv"] = comp["compress_kv_next"]
            shared["compress_len"] = comp["compress_len_next"]
            shared["index_k"] = comp["index_k_next"]
            diag["compress_kv_next"] = comp["compress_kv_next"]
            diag["index_k_next"] = comp["index_k_next"]
            if "kv_state_next" in comp:
                diag["kv_state_next"] = comp["kv_state_next"]
                diag["score_state_next"] = comp["score_state_next"]
        if layer["index_source"]:
            candidates_in = shared.get("candidates")
            compress_idx, candidates = build_indexer(
                b, layer, qr, x, start_pos, shared["compress_len"],
                shared["index_k"], candidates_in)
            shared["compress_idx"] = compress_idx
            if candidates is not None:
                shared["candidates"] = candidates
        else:
            compress_idx = shared["compress_idx"]
        diag["compress_len"] = shared["compress_len"]
        b.note_parallel_port(shared["compress_len"], TensorProto.INT64, [1])
        b.note_parallel_port(shared["compress_kv"], TensorProto.FLOAT,
                             [1, max_comp(ratio), HEAD_DIM])
        b.note_parallel_port(compress_idx, TensorProto.INT64, [1, "seq", IDX_TOPK])
        if shared.get("candidates") is not None:
            b.note_parallel_port(shared["candidates"], TensorProto.BOOL,
                                 [1, "seq", CFG["max_seq_len"]])
        comp_buf = b.reshape(shared["compress_kv"], -1, HEAD_DIM)
        idx_clamped = b.max_(compress_idx, b.i64(np.array([0], np.int64)))
        keys_comp = b.gather(comp_buf, idx_clamped, axis=0)  # [1,S,3,16]
        keys_comp = b.reshape(keys_comp, seq, IDX_TOPK, HEAD_DIM)
        valid_comp = b.reshape(
            b.greater(compress_idx, b.i64(np.array([-1], np.int64))), seq, IDX_TOPK)
        keys = b.concat([keys_window, keys_comp], axis=1)  # [S,4+3,16]
        valid = b.concat([valid_window, valid_comp], axis=1)  # [S,4+3]
    else:
        keys = keys_window
        valid = valid_window
    n_keys = WIN + (IDX_TOPK if ratio else 0)
    def project_heads(rank, query):
        heads = HEADS if rank is None else HEADS // 2
        groups = O_GROUPS if rank is None else O_GROUPS // 2
        if rank is not None:
            query = b.matmul(qr, b.rank_weight(f"L{i}.wq_b", 1, rank))
            query = rotate_query(b.reshape(query, -1, heads, HEAD_DIM), heads)
            query_view = b.reshape(query, 1, seq, heads, HEAD_DIM)
        else:
            query_view = diag["q_rope"]
        scores = b.reduce_sum(b.mul(b.unsqueeze(query, [2]),
                                    b.unsqueeze(keys, [1])), [-1], keepdims=0)
        scores = b.mul(scores, b.f32(np.array([HEAD_DIM ** -0.5], np.float32)))
        sink = b.rank_weight(f"L{i}.attn_sink", 0, rank)
        sink_col = b.expand(b.reshape(sink, 1, heads, 1), b.dims(seq, heads, 1))
        scores = b.concat([scores, sink_col], axis=-1)
        ones = b.expand(b.const(np.array([[True]])), b.dims(seq, 1))
        valid_with_sink = b.concat([valid, ones], axis=1)
        masked = b.where(b.unsqueeze(valid_with_sink, [1]), scores,
                         b.f32(np.array([-np.inf], np.float32)))
        probs = b.softmax(masked, axis=-1)
        zero_row = b.expand(b.const(np.array([0.0], np.float32)), b.dims(seq, 1, HEAD_DIM))
        values = b.concat([keys, zero_row], axis=1)
        out = b.reduce_sum(b.mul(b.unsqueeze(probs, [3]), b.unsqueeze(values, [1])),
                           [2], keepdims=0)
        out = apply_rope(b, out, rope_cos, rope_sin, positions,
                         tail_dims=[-1, heads, ROPE // 2, 2], nope_dim=HEAD_DIM - ROPE,
                         cos_dims=[-1, 1, ROPE // 2], inverse=True)
        attention_view = b.reshape(out, 1, seq, heads, HEAD_DIM)
        # The LoRA projection is block-diagonal over output groups.
        grouped_in = b.reshape(out, seq, groups, IN_PER_GROUP)
        wo_a = b.rank_weight(f"L{i}.wo_a", 0, rank)
        wo_a = b.reshape(b.transpose(wo_a, [0, 2, 1]), 1, groups, O_LORA, IN_PER_GROUP)
        grouped = b.reduce_sum(b.mul(b.unsqueeze(grouped_in, [2]), wo_a), [-1], keepdims=0)
        flat = b.reshape(grouped, seq, groups * O_LORA)
        partial = b.matmul(flat, b.rank_weight(f"L{i}.wo_b", 0, rank))
        return b.reshape(partial, 1, seq, DIM), query_view, attention_view

    if b.tensor_parallel:
        b.note_parallel_port(qr, TensorProto.FLOAT, ["seq", CFG["q_lora_rank"]])
        b.note_parallel_port(positions, TensorProto.INT64, ["seq"])
        b.note_parallel_port(keys, TensorProto.FLOAT, ["seq", n_keys, HEAD_DIM])
        b.note_parallel_port(valid, TensorProto.BOOL, ["seq", n_keys])
        b.note_parallel_port(seq, TensorProto.INT64, [1])
        attn_out, parts = b.rank_sum(i, "attention", [1, "seq", DIM],
                                     lambda rank: project_heads(rank, None))
        for part in parts:
            for tensor in part[1:]:
                b.note_parallel_port(tensor, TensorProto.FLOAT, [1, "seq", HEADS // 2, HEAD_DIM])
        diag["q_rope"] = b.concat([part[1] for part in parts], axis=2)
        diag["attn_o"] = b.concat([part[2] for part in parts], axis=2)
    else:
        attn_out, _, diag["attn_o"] = project_heads(None, q)
    result = {
        "attn_out": attn_out,
        "window_kv_next": ring_next,
        "window_cursor_next": cursor_next,
        "diag": diag,
        "compress_idx": compress_idx,
        "candidates": candidates,
        "n_keys": n_keys,
    }
    return result


def build_moe(b: Builder, layer: dict, x):
    i = layer["layer"]
    seq = b.dim_of(x, 1)
    x2 = b.reshape(x, -1, DIM)  # [S,64]
    scores = b.linear(x2, f"L{i}.gate_w")
    scores = b.mul(scores, b.f32(np.array([1.0 / CFG["gate_temp"]], np.float32)))
    scores = b.sqrt(b.softplus(scores))
    selection = b.add(scores, b.reshape(b.w(f"L{i}.gate_b"), 1, -1))
    mask = selection
    expert_ids = b.range_(b.i64(np.array([0], np.int64)),
                          b.i64(np.array([CFG["n_routed_experts"]], np.int64)),
                          b.i64(np.array([1], np.int64)))
    pos_ids = b.reshape(expert_ids, 1, -1)  # [1,8]
    idx_cols, weight_cols = [], []
    for _ in range(CFG["n_activated_experts"]):
        idx = b.argmax(mask, axis=-1)  # [S]
        idx_cols.append(b.unsqueeze(idx, [1]))
        weight_cols.append(b.gather_elements(scores, b.unsqueeze(idx, [1]), axis=1))
        mask = b.where(b.equal(b.unsqueeze(idx, [1]), pos_ids),
                       b.f32(np.array([-np.inf], np.float32)), mask)
    idx = b.concat(idx_cols, axis=1)  # [S,2]
    weights = b.concat(weight_cols, axis=1)  # [S,2]
    if CFG["norm_topk_prob"] and CFG["n_activated_experts"] > 1:
        weights = b.div(weights, b.add(b.reduce_sum(weights, [-1], keepdims=1),
                                       b.f32(np.array([1e-20], np.float32))))
    weights = b.mul(weights, b.f32(np.array([CFG["route_scale"]], np.float32)))
    experts = CFG["n_routed_experts"]
    activated = CFG["n_activated_experts"]

    def expert(prefix, rank):
        gate = b.matmul(x2, b.rank_weight(f"{prefix}.w1", 1, rank))
        up = b.matmul(x2, b.rank_weight(f"{prefix}.w3", 1, rank))
        limit = CFG["swiglu_limit"]
        up = b.min_(b.max_(up, b.f32(np.array([-limit], np.float32))),
                    b.f32(np.array([limit], np.float32)))
        gate = b.min_(gate, b.f32(np.array([limit], np.float32)))
        product = b.mul(b.mul(gate, b.sigmoid(gate)), up)
        return b.matmul(product, b.rank_weight(f"{prefix}.w2", 0, rank))

    def gather_experts(outputs, indices):
        stacked = b.concat([b.unsqueeze(o, [1]) for o in outputs], axis=1)
        return b.gather_elements(stacked, b.expand(b.unsqueeze(indices, [-1]),
                                                   b.dims(seq, activated, DIM)), axis=1)

    if not b.expert_parallel:
        routed_outs = [expert(f"L{i}.moe.e{e}", None) for e in range(experts)]
        if b.tensor_parallel:
            # These values cross the shared-expert reduction in the TP-only plan.
            for output in routed_outs:
                b.note_parallel_port(output, TensorProto.FLOAT, ["seq", DIM])
            b.note_parallel_port(idx, TensorProto.INT64, ["seq", activated])
            b.note_parallel_port(weights, TensorProto.FLOAT, ["seq", activated])
            b.note_parallel_port(seq, TensorProto.INT64, [1])

    def shared_expert(rank):
        return (expert(f"L{i}.moe.shared", rank),)

    if b.tensor_parallel:
        b.note_parallel_port(x2, TensorProto.FLOAT, ["seq", DIM])
        shared, _ = b.rank_sum(i, "shared-expert", ["seq", DIM], shared_expert)
    else:
        shared = shared_expert(None)[0]

    if b.expert_parallel:
        if experts % 2:
            raise ValueError("the toy routed expert count must divide between two ranks")
        count = experts // 2

        def routed_rank(rank):
            begin = rank * count
            outs = [expert(f"L{i}.moe.e{e}", None) for e in range(begin, begin + count)]
            local = b.sub(idx, b.i64(np.array([begin], np.int64)))
            zero = b.i64(np.array([0], np.int64))
            maximum = b.i64(np.array([count - 1], np.int64))
            owned = b.logical_and(b.less_equal(zero, local), b.less_equal(local, maximum))
            # Clamp solely for GatherElements. An unowned choice contributes zero.
            safe = b.min_(b.max_(local, zero), maximum)
            gathered = gather_experts(outs, safe)
            gathered = b.where(b.unsqueeze(owned, [-1]), gathered,
                               b.f32(np.array([0.0], np.float32)))
            return (b.reduce_sum(b.mul(gathered, b.unsqueeze(weights, [-1])),
                                 [1], keepdims=0),)

        b.note_parallel_port(x2, TensorProto.FLOAT, ["seq", DIM])
        b.note_parallel_port(idx, TensorProto.INT64, ["seq", activated])
        b.note_parallel_port(weights, TensorProto.FLOAT, ["seq", activated])
        b.note_parallel_port(seq, TensorProto.INT64, [1])
        routed, _ = b.rank_sum(i, "routed-experts", ["seq", DIM], routed_rank)
    else:
        gathered = gather_experts(routed_outs, idx)
        routed = b.reduce_sum(b.mul(gathered, b.unsqueeze(weights, [-1])), [1], keepdims=0)
    out = b.add(routed, shared)
    return b.reshape(out, 1, seq, DIM), idx, weights


def build_block(b: Builder, layer: dict, h, pre_mix, start_pos, state, shared):
    i = layer["layer"]
    residual = h
    attn_pre, attn_post, attn_comb = build_hc_mixes(b, layer, h, "attn")
    x = b.rmsnorm(hc_pre(b, h, pre_mix), f"L{i}.attn_norm")
    attn = build_attention(b, layer, x, start_pos, state, shared)
    x = hc_post(b, attn["attn_out"], residual, attn_post, attn_comb)
    residual = x
    ffn_pre, ffn_post, ffn_comb = build_hc_mixes(b, layer, x, "ffn")
    x = b.rmsnorm(hc_pre(b, x, attn_pre), f"L{i}.ffn_norm")
    x, moe_idx, moe_weights = build_moe(b, layer, x)
    x = hc_post(b, x, residual, ffn_post, ffn_comb)
    return x, ffn_pre, attn, moe_idx, moe_weights


# --------------------------------------------------------------------------------------
# Artifacts and state contracts.
# --------------------------------------------------------------------------------------
def artifact_specs():
    return [
        {"id": "full", "file": "deepseek_v41_toy_full.onnx", "layers": (0, 8),
         "has_embed": True, "has_head": True, "engram_layers": [1, 4], "role": None},
        {"id": "role0", "file": "deepseek_v41_toy_role0.onnx", "layers": (0, 4),
         "has_embed": True, "has_head": False, "engram_layers": [1], "role": "stage0"},
        {"id": "role1", "file": "deepseek_v41_toy_role1.onnx", "layers": (4, 8),
         "has_embed": False, "has_head": True, "engram_layers": [4], "role": "stage1"},
    ]


def state_slot_specs(prefix: str, layers, engram_layers):
    slots = []
    for i in layers:
        layer = LAYERS[i]
        slots.append({
            "name": f"{prefix}.layer{i}.window_kv", "layer": i, "kind": "window_kv",
            "dtype": "float32", "shape": [1, WIN, HEAD_DIM],
            "init": {"kind": "zeros"},
            "successor": f"{prefix}.layer{i}.window_kv.next",
            "compare": {"mode": "prefix_rows",
                        "cursor": f"{prefix}.layer{i}.window_cursor.next"},
        })
        slots.append({
            "name": f"{prefix}.layer{i}.window_cursor", "layer": i,
            "kind": "window_cursor", "dtype": "int64", "shape": [1],
            "init": {"kind": "value", "value": 0},
            "successor": f"{prefix}.layer{i}.window_cursor.next",
            "compare": {"mode": "exact"},
        })
        if layer["kv_source"]:
            capacity = max_comp(layer["compress_ratio"])
            slots.append({
                "name": f"{prefix}.layer{i}.compress_kv", "layer": i,
                "kind": "compress_kv", "dtype": "float32",
                "shape": [1, capacity, HEAD_DIM], "init": {"kind": "zeros"},
                "successor": f"{prefix}.layer{i}.compress_kv.next",
                "compare": {"mode": "full"},
            })
            slots.append({
                "name": f"{prefix}.layer{i}.index_k", "layer": i, "kind": "index_k",
                "dtype": "float32", "shape": [1, capacity, IDX_DIM],
                "init": {"kind": "zeros"},
                "successor": f"{prefix}.layer{i}.index_k.next",
                "compare": {"mode": "full"},
            })
            slots.append({
                "name": f"{prefix}.layer{i}.compress_len", "layer": i,
                "kind": "compress_len", "dtype": "int64", "shape": [1],
                "init": {"kind": "value", "value": 0},
                "successor": f"{prefix}.layer{i}.compress_len.next",
                "compare": {"mode": "exact"},
            })
            if layer["compress_ratio"] > 1:
                ratio = layer["compress_ratio"]
                for kind, init in (("kv_state", {"kind": "zeros"}),
                                   ("score_state", {"kind": "neg_inf"})):
                    slots.append({
                        "name": f"{prefix}.layer{i}.{kind}", "layer": i, "kind": kind,
                        "dtype": "float32", "shape": [1, ratio, HEAD_DIM],
                        "init": init,
                        "successor": f"{prefix}.layer{i}.{kind}.next",
                        # valid remainder rows = (absolute token count) % ratio
                        "compare": {"mode": "remainder_rows",
                                    "cursor": f"{prefix}.layer{i}.window_cursor.next",
                                    "ratio": ratio},
                    })
    if engram_layers:
        slots.append({
            "name": f"{prefix}.engram_tail", "layer": None, "kind": "engram_tail",
            "dtype": "int64", "shape": [1, NGRAM - 1],
            "init": {"kind": "value", "value": int(build_token_map()[0][CFG["engram_pad_id"]])},
            "successor": f"{prefix}.engram_tail.next",
            "compare": {"mode": "exact"},
        })
    return slots


def build_artifact(artifact, store: WeightStore, *, layer_starts: list[int] | None = None,
                   parallel: str = "none"):
    prefix = artifact["id"]
    lo, hi = artifact["layers"]
    b = Builder(prefix, store, parallel)
    input_ids = f"{prefix}.input_ids"
    b.add_input(input_ids, TensorProto.INT64, [1, "seq"])
    if not artifact["has_embed"]:
        b.add_input(f"{prefix}.epoch_input.h", TensorProto.FLOAT,
                    [1, "seq", HC, DIM])
        b.add_input(f"{prefix}.epoch_input.pre_mix", TensorProto.FLOAT,
                    [1, "seq", HC])
    slots = state_slot_specs(prefix, range(lo, hi), artifact["engram_layers"])
    slot_names = {}
    layer_slots = {}
    slot_dtype = {}
    for slot in slots:
        dtype = TensorProto.FLOAT if slot["dtype"] == "float32" else TensorProto.INT64
        b.add_input(slot["name"], dtype, slot["shape"])
        slot_names[(slot["layer"], slot["kind"])] = slot["name"]
        slot_dtype[(slot["layer"], slot["kind"])] = dtype
        if slot["layer"] is not None:
            layer_slots.setdefault(slot["layer"], {})[slot["kind"]] = slot["name"]
    start_pos = slot_names[(lo, "window_cursor")]
    if b.parallel:
        # One CALL owns the persistent port. Later CALLs consume its epoch projection.
        start_pos = b.op("Identity", [start_pos])
        b.note_parallel_port(start_pos, TensorProto.INT64, [1])
    if artifact["has_embed"]:
        h = b.gather(b.w("embed"), input_ids, axis=0)  # [1,S,64]
        h = b.expand(b.reshape(h, 1, b.dim_of(input_ids, 1), 1, DIM),
                     b.dims(1, b.dim_of(input_ids, 1), HC, DIM))
        pre_mix = b.expand(b.const(np.array([[[1.0, 0.0, 0.0, 0.0]]], np.float32)),
                           b.dims(1, b.dim_of(input_ids, 1), HC))
    else:
        h = f"{prefix}.epoch_input.h"
        pre_mix = f"{prefix}.epoch_input.pre_mix"
    compiled = []
    tail_next = None
    hash_by_layer = {}
    if artifact["engram_layers"]:
        engram_hashes = build_engram_hashes(b, artifact["engram_layers"])
        hash_by_layer, tail_next = engram_hashes(
            input_ids, slot_names[(None, "engram_tail")], start_pos)
    shared = {}
    diag_outputs = []
    boundary = {}
    for i in range(lo, hi):
        if layer_starts is not None:
            layer_starts.append(len(b.nodes))
        layer = LAYERS[i]
        if layer["engram"]:
            h, gate = build_engram_apply(b, i, h, hash_by_layer[i])
            diag_outputs.append((f"{prefix}.diag.L{i}.engram_hash", TensorProto.INT64,
                                 [1, "seq", N_HASH_COLS], hash_by_layer[i]))
            diag_outputs.append((f"{prefix}.diag.L{i}.engram_gate", TensorProto.FLOAT,
                                 [1, "seq", HC], gate))
        h, pre_mix, attn, moe_idx, moe_weights = build_block(
            b, layer, h, pre_mix, start_pos, layer_slots[i], shared)
        diag_outputs.append((f"{prefix}.diag.L{i}.h_out", TensorProto.FLOAT,
                             [1, "seq", HC, DIM], h))
        diag_outputs.append((f"{prefix}.diag.L{i}.pre_mix_out", TensorProto.FLOAT,
                             [1, "seq", HC], pre_mix))
        diag_outputs.append((f"{prefix}.diag.L{i}.window_pos", TensorProto.INT64,
                             [1, "seq", WIN], attn["diag"]["window_pos"]))
        diag_outputs.append((f"{prefix}.diag.L{i}.attn_out", TensorProto.FLOAT,
                             [1, "seq", DIM], attn["attn_out"]))
        diag_outputs.append((f"{prefix}.diag.L{i}.q_rope", TensorProto.FLOAT,
                             [1, "seq", HEADS, HEAD_DIM], attn["diag"]["q_rope"]))
        diag_outputs.append((f"{prefix}.diag.L{i}.kv_rope", TensorProto.FLOAT,
                             [1, "seq", HEAD_DIM], attn["diag"]["kv_rope"]))
        diag_outputs.append((f"{prefix}.diag.L{i}.attn_o", TensorProto.FLOAT,
                             [1, "seq", HEADS, HEAD_DIM], attn["diag"]["attn_o"]))
        diag_outputs.append((f"{prefix}.diag.L{i}.moe_experts", TensorProto.INT64,
                             [1, "seq", CFG["n_activated_experts"]],
                             b.reshape(moe_idx, 1, b.dim_of(input_ids, 1),
                                       CFG["n_activated_experts"])))
        diag_outputs.append((f"{prefix}.diag.L{i}.moe_weights", TensorProto.FLOAT,
                             [1, "seq", CFG["n_activated_experts"]],
                             b.reshape(moe_weights, 1, b.dim_of(input_ids, 1),
                                       CFG["n_activated_experts"])))
        if layer["compress_ratio"] > 0:
            diag_outputs.append((f"{prefix}.diag.L{i}.compress_idx", TensorProto.INT64,
                                 [1, "seq", IDX_TOPK], attn["compress_idx"]))
            diag_outputs.append((f"{prefix}.diag.L{i}.compress_len", TensorProto.INT64,
                                 [1], b.reshape(attn["diag"]["compress_len"], 1)))
        if layer["candidate_source"]:
            diag_outputs.append((f"{prefix}.diag.L{i}.candidates", TensorProto.BOOL,
                                 [1, "seq", CFG["max_seq_len"]], attn["candidates"]))
        if i == 3:
            boundary["h"] = h
            boundary["pre_mix"] = pre_mix
        for kind in layer_slots[i]:
            if kind == "window_kv":
                value = attn["window_kv_next"]
            elif kind == "window_cursor":
                value = attn["window_cursor_next"]
            elif kind == "compress_kv":
                value = attn["diag"]["compress_kv_next"]
            elif kind == "index_k":
                value = attn["diag"]["index_k_next"]
            elif kind == "compress_len":
                value = attn["diag"]["compress_len"]
            elif kind == "kv_state":
                value = attn["diag"]["kv_state_next"]
            elif kind == "score_state":
                value = attn["diag"]["score_state_next"]
            else:  # pragma: no cover
                raise AssertionError(kind)
            compiled.append((kind, i, value, slot_dtype[(i, kind)]))
    # logits / epoch outputs
    if artifact["has_head"]:
        logits = b.linear(b.rmsnorm(hc_pre(b, h, pre_mix), "final_norm"), "head")
        diag_outputs.append((f"{prefix}.logits", TensorProto.FLOAT,
                             [1, "seq", CFG["vocab_size"]], logits))
    if artifact["has_embed"]:
        diag_outputs.append((f"{prefix}.epoch_output.h", TensorProto.FLOAT,
                             [1, "seq", HC, DIM], boundary["h"]))
        diag_outputs.append((f"{prefix}.epoch_output.pre_mix", TensorProto.FLOAT,
                             [1, "seq", HC], boundary["pre_mix"]))
    # graph outputs: state successors first, then diagnostics
    succ_outputs = []
    compiled_map = {(i, kind): (value, dtype) for kind, i, value, dtype in compiled}
    for slot in slots:
        if slot["layer"] is None:
            continue
        value, dtype = compiled_map[(slot["layer"], slot["kind"])]
        succ_outputs.append((slot["successor"], dtype, slot["shape"], value))
    if artifact["engram_layers"]:
        succ_outputs.append((f"{prefix}.engram_tail.next", TensorProto.INT64,
                             [1, NGRAM - 1], tail_next))
    for name, dtype, shape, value in succ_outputs + diag_outputs:
        b.note_parallel_port(value, dtype, shape)
        b.add_output(name, dtype, shape)
        b.op("Identity", [value], n_out=1)
        b.nodes[-1].output[0] = name
    model = helper.make_model(
        helper.make_graph(b.nodes, prefix, b.inputs, b.outputs, b.inits),
        opset_imports=[helper.make_opsetid("", 18)],
        producer_name="ndnsf-spec272-toygen",
        doc_string=f"DeepSeek-V4.1-Flash-1017 isomorphic FP32 toy artifact {prefix}",
    )
    model.ir_version = 9
    boundaries = {value.name for value in b.inputs + b.outputs}
    for name, (dtype, shape) in b.parallel_ports.items():
        if name not in boundaries:
            model.graph.value_info.add().CopyFrom(helper.make_tensor_value_info(name, dtype, shape))
    onnx.checker.check_model(model)
    dtype_name = {TensorProto.INT64: "int64", TensorProto.FLOAT: "float32",
                  TensorProto.BOOL: "bool"}
    meta = {
        "id": prefix,
        "file": artifact["file"],
        "layers": [lo, hi],
        "has_embed": artifact["has_embed"],
        "has_head": artifact["has_head"],
        "engram_layers": list(artifact["engram_layers"]),
        "role": artifact["role"],
        "state_slots": slots,
        "inputs": [{"name": vi.name,
                    "dtype": dtype_name[vi.type.tensor_type.elem_type],
                    "shape": [(dim.dim_value if dim.HasField("dim_value") else "seq")
                              for dim in vi.type.tensor_type.shape.dim]}
                   for vi in b.inputs],
        "outputs": [{"name": vi.name,
                     "dtype": dtype_name[vi.type.tensor_type.elem_type],
                     "shape": [(dim.dim_value if dim.HasField("dim_value") else "seq")
                               for dim in vi.type.tensor_type.shape.dim]}
                    for vi in b.outputs],
        "weight_names": sorted(b._winit.keys()),
    }
    if b.parallel_phases:
        meta["parallel_phases"] = b.parallel_phases
    return model, meta


def build_tie_probe():
    x = helper.make_tensor_value_info("x", TensorProto.FLOAT, [6])
    y = helper.make_tensor_value_info("y", TensorProto.INT64, [])
    node = helper.make_node("ArgMax", ["x"], ["y"], axis=0, keepdims=0,
                            select_last_index=0)
    graph = helper.make_graph([node], "tie_probe", [x], [y])
    model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 18)],
                              producer_name="ndnsf-spec272-toygen")
    model.ir_version = 9
    onnx.checker.check_model(model)
    return model


# --------------------------------------------------------------------------------------
# Facts.
# --------------------------------------------------------------------------------------
def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def initializer_digest(model: onnx.ModelProto) -> str:
    entries = []
    for init in model.graph.initializer:
        arr = numpy_helper.to_array(init)
        entries.append((init.name, str(arr.dtype), tuple(arr.shape), arr.tobytes()))
    entries.sort(key=lambda e: e[0])
    h = hashlib.sha256()
    for name, dtype, shape, payload in entries:
        h.update(name.encode())
        h.update(b"|" + dtype.encode() + b"|" + str(shape).encode() + b"|")
        h.update(hashlib.sha256(payload).digest() + b"\n")
    return h.hexdigest()


def plan_case(prompt, num_decode_steps):
    """Structural expectations only (no model math): cursors and compression lengths."""
    steps = []
    start = 0
    length = len(prompt)
    for k in range(1 + num_decode_steps):
        total = start + length
        step = {
            "step": k,
            "kind": "prefill" if k == 0 else "decode",
            "start_pos": start,
            "input_len": length,
            "input_ids": list(prompt) if k == 0 else None,
            "input_source": ("fixed prompt" if k == 0 else
                             "previous step generated token (eager reference)"),
            "consumed_tokens_after": total,
            "window_cursor_after": total,
            "window_ring_fill": min(total, WIN),
            "engram_tail_positions": [max(0, total - (NGRAM - 1)), total],
            "layers": {},
        }
        for layer in LAYERS:
            ratio = layer["compress_ratio"]
            if ratio <= 0:
                continue
            step["layers"][str(layer["layer"])] = {
                "compress_len_after": total // ratio,
                "pending_ratio_tail_after": total % ratio,
                "groups_visible": total // ratio,
            }
        steps.append(step)
        start = total
        length = 1
    token_map, _ = build_token_map()
    pad_compressed = token_map[CFG["engram_pad_id"]]
    tail = [pad_compressed] * (NGRAM - 1)
    recent = [token_map[t] for t in prompt[-3:]]
    tail = tail + recent
    return {
        "prompt": list(prompt),
        "num_decode_steps": num_decode_steps,
        "num_outputs": 1 + num_decode_steps,
        "steps": steps,
        "engram_tail_after_prefill": tail[-(NGRAM - 1):],
    }


def build_facts(artifacts_meta, model_hashes, init_hashes, store):
    token_map, compressed_vocab = build_token_map()
    primes = build_engram_primes()
    offsets = build_engram_offsets(primes)
    num_embeddings = build_engram_num_embeddings(primes, offsets)
    multipliers = build_engram_multipliers(compressed_vocab)
    weights_meta = {}
    for name in sorted(store.arrays):
        arr = np.ascontiguousarray(store.arrays[name])
        weights_meta[name] = {
            "shape": list(arr.shape),
            "dtype": str(arr.dtype),
            "sha256": sha256_bytes(arr.tobytes()),
            "orientation": "MatMul-ready (official [out,in] weights transposed where used)",
        }
    layer_schedule = []
    for layer in LAYERS:
        ratio = layer["compress_ratio"]
        layer_schedule.append({
            "layer": layer["layer"],
            "kind": layer["kind"],
            "compress_ratio": ratio,
            "kv_source": layer["kv_source"],
            "index_source": layer["index_source"],
            "candidate_source": layer["candidate_source"],
            "engram": layer["engram"],
            "owns_compress_kv": layer["kv_source"],
            "owns_index_k": layer["kv_source"],
            "reuses_compress_kv": ratio > 0 and not layer["kv_source"],
            "reuses_index_topk": ratio > 0 and not layer["index_source"],
            "candidate_consumer": (CFG["candidate_source_layer"] >= 0
                                   and CFG["candidate_source_layer"] < layer["layer"]),
        })
    return {
        "schema": FACTS_SCHEMA,
        "toy_version": TOY_VERSION,
        "seed": SEED,
        "source": {
            "official_snapshot": "/home/tma1/.cache/ndnsf/spec272/hf-source",
            "model_revision": "1bae0e1088993b9b82de08f59de5be5a34e42170",
            "files": ["inference_model.py", "inference_engram.py",
                      "inference_config.json", "config.json"],
            "unavailable_locally": ["kernel.py (sparse_attn, hc_split_sinkhorn,",
                                    "act_quant/fp8_gemm/fp4_gemm bodies)",
                                    "generate.py", "tokenizer.json"],
        },
        "config": dict(CFG),
        "layer_schedule": layer_schedule,
        "roles": [
            {"id": "role0", "stage": "stage0", "layers": [0, 4], "artifact": "role0",
             "epoch_inputs": ["input_ids"], "epoch_outputs": ["h", "pre_mix"],
             "notes": ("embedding -> layers 0..3; emits mHC h[B,S,4,D] and pre_mix"
                       "[B,S,4] for stage 1")},
            {"id": "role1", "stage": "stage1", "layers": [4, 8], "artifact": "role1",
             "epoch_inputs": ["input_ids", "h", "pre_mix"],
             "epoch_outputs": ["logits"],
             "notes": "layers 4..7 -> final RMSNorm -> output head"},
        ],
        "tokens": {
            "bos_token_id": CFG["bos_token_id"],
            "eos_token_id": CFG["eos_token_id"],
            "pad_token_id": CFG["pad_token_id"],
            "prepend_bos": TOKENS["prepend_bos"],
            "prompt": TOKENS["prompt"],
            "num_outputs": TOKENS["num_outputs"],
            "num_decode_steps": TOKENS["num_decode_steps"],
            "stop_policy": ("greedy argmax; stop when eos_token_id is produced; the frozen "
                            "fixture path must not produce EOS in the 4 outputs"),
            "short_prompt": TOKENS["short_prompt"],
            "short_num_outputs": TOKENS["short_num_outputs"],
            "short_num_decode_steps": TOKENS["short_num_decode_steps"],
            "max_seq_len": CFG["max_seq_len"],
            "window_size": WIN,
            "short_case_purpose": ("prompt shorter than one compression group: zero visible "
                                   "compressed history path"),
        },
        "engram": {
            "layer_ids": list(CFG["engram_layer_ids"]),
            "max_ngram_size": NGRAM,
            "n_heads": ENG_HEADS,
            "head_dim": ENG_DIM,
            "pad_id": CFG["engram_pad_id"],
            "pad_compressed_id": token_map[CFG["engram_pad_id"]],
            "compressed_vocab_size": compressed_vocab,
            "token_map": token_map,
            "num_embeddings": num_embeddings,
            "primes": primes,
            "offsets": offsets,
            "multipliers": multipliers.tolist(),
            "n_hash_cols": N_HASH_COLS,
            "state": ("per-role normalized-ID tail of the last max_ngram_size-1 tokens; "
                      "initialized with the pad compressed id, advanced once per forward"),
            "dead_token_path": "not modeled (toy is text-only; no image spans)",
            "normalization": ("NFKC + NFD + strip accents + lowercase + collapse "
                              "whitespace + strip (minimal stable equivalent of the "
                              "official tokenizers normalizer Sequence)"),
            "surface_table": [surface_text(i) for i in range(CFG["vocab_size"])],
        },
        "artifacts": artifacts_meta,
        "weights": weights_meta,
        "artifact_digests": {aid: {"file_sha256": model_hashes[aid],
                                   "initializer_sha256": init_hashes[aid]}
                             for aid in model_hashes},
        "compare": {
            "formula": "abs(actual - reference) <= atol + rtol * abs(reference)",
            "atol": ATOL,
            "rtol": RTOL,
            "float_dtype": "float32",
            "discrete": ("greedy token ids, top-k indices, candidate bitmap, compress_len, "
                         "window cursor, MoE expert indices, Engram hash ids and tail must "
                         "match exactly"),
            "state_rules": {
                "window_kv": ("compare valid prefix rows = min(window_cursor_after, "
                              "window_size)"),
                "compress_kv": "full tensor (sequential append from zero-filled buffer)",
                "index_k": "full tensor (sequential append from zero-filled buffer)",
                "kv_state/score_state": ("valid remainder rows = last_consumed % "
                                         "compress_ratio"),
                "engram_tail": "exact (canonical last <=3 compressed ids, pad-filled)",
            },
            "tie_rule": ("ArgMax with select_last_index=0 (lowest position wins) for every "
                         "top-k selection; frozen by tie_probe.onnx"),
        },
        "assumptions": [
            "attention sink is modeled as one extra zero-value logit per query/head in the "
            "softmax, because kernel.py (sparse_attn body) is not in the frozen local "
            "snapshot",
            "mHC coefficient split is a documented reconstruction: pre/post = sigmoid("
            "mixes*scale+base), comb = 20 alternating row/column Sinkhorn normalizations "
            "of softmax(mixes*scale+base), because hc_split_sinkhorn is unavailable locally",
            "quantization (act_quant, fp8_gemm, fp4_gemm) is intentionally absent: the toy "
            "is FP32 and reproduces only the mathematical operator chain",
            "YaRN/rope_scaling is disabled (original_seq_len = 0); plain rope_theta for SWA "
            "layers and compress_rope_theta for compressed layers",
            "image/vision (ViT, aligner, DEAD engram tokens) and DSpark/MTP are out of "
            "scope for T01",
        ],
        "expected": {
            "main": plan_case(TOKENS["prompt"], TOKENS["num_decode_steps"]),
            "short": plan_case(TOKENS["short_prompt"], TOKENS["short_num_decode_steps"]),
            "generated_token_stream_source": ("eager_reference.py writes "
                                              "generated/reference_expected.json and "
                                              "generated/reference_outputs.npz"),
            "tie_probe": {
                "file": "tie_probe.onnx",
                "input": [3.0, 3.0, -1.0, 5.0, 5.0, 0.0],
                "expected_choice": 3,
                "all_tie_input": [2.0, 2.0, 2.0, 2.0, 2.0, 2.0],
                "all_tie_expected_choice": 0,
            },
        },
    }


# --------------------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------------------
def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT)
    parser.add_argument("--parallel", choices=("none", "tp", "ep", "tp-ep"), default="none",
                        help="emit physical rank branches for the local toy")
    args = parser.parse_args(argv)
    out_dir = args.out
    out_dir.mkdir(parents=True, exist_ok=True)

    specs = weight_specs()
    fixed = build_fixed_arrays(specs)
    store = WeightStore(specs, fixed)
    for name in list(specs) + list(fixed):
        store.get(name)

    generated = {}
    artifacts_meta = {}
    model_hashes = {}
    init_hashes = {}
    for artifact in artifact_specs():
        model, meta = build_artifact(artifact, store, parallel=args.parallel)
        path = out_dir / artifact["file"]
        path.write_bytes(model.SerializeToString())
        artifacts_meta[artifact["id"]] = meta
        model_hashes[artifact["id"]] = sha256_file(path)
        init_hashes[artifact["id"]] = initializer_digest(model)
        generated[artifact["file"]] = model_hashes[artifact["id"]]

    probe_path = out_dir / "tie_probe.onnx"
    probe_path.write_bytes(build_tie_probe().SerializeToString())
    generated["tie_probe.onnx"] = sha256_file(probe_path)

    npz_path = out_dir / "weights.npz"
    np.savez(npz_path, **{name: store.get(name) for name in sorted(store.arrays)})
    generated["weights.npz"] = sha256_file(npz_path)

    facts = build_facts(artifacts_meta, model_hashes, init_hashes, store)
    if args.parallel != "none":
        facts["parallel_layout"] = args.parallel
    facts["files"] = dict(generated)
    facts_path = out_dir / "facts.json"
    facts_path.write_text(json.dumps(facts, indent=2, sort_keys=True) + "\n")
    generated["facts.json"] = sha256_file(facts_path)

    manifest = {
        "schema": "ndnsf.spec272.deepseek_v41_toy.manifest/1",
        "toy_version": TOY_VERSION,
        "seed": SEED,
        "generator": Path(__file__).name,
        "python": "fixture interpreter: /home/tma1/.cache/ndnsf/spec261/"
                  "integration.bGpgKVHY/assets/yolo-export/bin/python",
        "files": dict(sorted(generated.items())),
    }
    (out_dir / "manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n")

    print(json.dumps({
        "ok": True,
        "out": str(out_dir),
        "artifacts": {aid: {"file": artifacts_meta[aid]["file"],
                            "file_sha256": model_hashes[aid],
                            "initializer_sha256": init_hashes[aid]}
                      for aid in model_hashes},
        "weights_sha256": generated["weights.npz"],
        "engram_compressed_vocab_size": facts["engram"]["compressed_vocab_size"],
        "engram_num_embeddings": facts["engram"]["num_embeddings"],
        "nodes": {aid: len(onnx.load(out_dir / artifacts_meta[aid]["file"]).graph.node)
                  for aid in artifacts_meta},
    }, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
