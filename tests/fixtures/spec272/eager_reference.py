#!/usr/bin/env python3
"""Independent NumPy eager reference for the Spec 272 DeepSeek-V4.1-Flash toy.

This is the second, independent implementation of the toy forward pass. It mirrors the
official frozen sources (``inference_model.py`` / ``inference_engram.py``) with the
official prefill/decode branches and its own state updates (ring KV, compressed-KV cache,
pending ratio tail, index-K cache, Engram full token cache). It reads ONLY:

  * ``generated/facts.json`` (config, Engram layout, tokens, layer schedule)
  * ``generated/weights.npz`` (the deterministic raw weights/facts arrays)
  * the fixed token stream from the facts JSON

It never reads an ONNX file, never imports the generator and never reuses the generator's
state-update implementation.

Outputs (next to facts.json):

  generated/reference_outputs.npz   every per-step float/discrete reference tensor
  generated/reference_expected.json generation tokens + step metadata + key schema

Mechanisms covered: embedding, RMSNorm, RoPE (plain + compressed-latent theta), sliding
window ring KV with wraparound, CSA2 Full/Reuse/Reindex with Compressor ratio 1/2 and the
pending ratio tail, Indexer with two-level selection (candidate blocks + index top-k),
attention sink, grouped output LoRA, q LoRA, mHC residual stream with Sinkhorn coefficients
and pre_mix handoff, MoE sqrtsoftplus + correction bias + shared expert, Engram 2-4 gram
hashing with normalized token map and gating, final norm and output head.

Frozen assumptions (same list as facts.assumptions): attention sink is one extra zero-value
logit; mHC coefficient split is the documented reconstruction; FP32 (no quantization);
no YaRN; text-only (no image/DEAD tokens); no DSpark/MTP.
"""

from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
DEFAULT_GENERATED = HERE / "generated"


# --------------------------------------------------------------------------------------
# Small numpy helpers (official formulas; independent implementation).
# --------------------------------------------------------------------------------------
def rmsnorm(x, weight, eps):
    x32 = x.astype(np.float32)
    var = np.mean(x32 * x32, axis=-1, keepdims=True, dtype=np.float32)
    rstd = (1.0 / np.sqrt(var + np.float32(eps))).astype(np.float32)
    return (weight.astype(np.float32) * (x32 * rstd)).astype(np.float32)


def softmax(x, axis):
    x = x - np.max(x, axis=axis, keepdims=True)
    e = np.exp(x)
    return e / np.sum(e, axis=axis, keepdims=True)


def silu(x):
    return x * (1.0 / (1.0 + np.exp(-x)))


def rope(x, cos_tab, sin_tab, positions, inverse=False, rope_dim=8):
    """Rotate the trailing `rope_dim` dims of x (official apply_rotary_emb)."""
    rd = rope_dim
    if x.shape[-1] < rd:
        raise AssertionError(f"x last dim {x.shape[-1]} < rope_dim {rd}")
    prefix = x[..., :-rd]
    x = x[..., -rd:]
    lead = x.shape[:-1]
    pair = x.reshape(*lead, rd // 2, 2)
    even = pair[..., 0]
    odd = pair[..., 1]
    c = cos_tab[positions].astype(np.float32)
    s = sin_tab[positions].astype(np.float32)
    extra = len(lead) - 1
    c = c.reshape((c.shape[0],) + (1,) * extra + (rd // 2,))
    s = s.reshape((s.shape[0],) + (1,) * extra + (rd // 2,))
    if inverse:
        s = -s
    out_even = even * c - odd * s
    out_odd = even * s + odd * c
    stitched = np.stack([out_even, out_odd], axis=-1)
    rotated = stitched.reshape(*lead, rd)
    if prefix.size == 0:
        return rotated
    return np.concatenate([prefix, rotated], axis=-1)


def linear(x, weight):
    return np.matmul(x, weight.astype(np.float32))


def topk_positions(scores, k):
    """Frozen deterministic top-k: rank rule, ties go to the lowest position.

    rank[p] = #{q: score_q > score_p} + #{q < p: score_q == score_p}
    Returns the selected positions in descending-score order (ties ascending index),
    matching the generated graph's repeated ArgMax(select_last_index=0) selection.
    """
    flat = scores.reshape(-1)
    n = flat.size
    greater = (flat[None, :] > flat[:, None]).sum(axis=1)
    eq = flat[None, :] == flat[:, None]
    idx = np.arange(n)
    lower = idx[:, None] < idx[None, :]  # lower[q,p] = q < p
    tie = (eq & lower).sum(axis=0)  # tie[p] = #{q < p: eq[q,p]}
    rank = greater + tie
    order = np.argsort(rank, kind="stable")
    take = min(int(k), n)
    return order[:take]


def topk_rank_map(scores):
    """Per-row rank map (rows are queries, columns are positions).

    rank[s,p] = #{q: score[s,q] > score[s,p]} + #{q < p: score[s,q] == score[s,p]}.
    """
    scores = np.atleast_2d(scores)
    seq, n = scores.shape
    greater = (scores[:, :, None] > scores[:, None, :]).sum(axis=1)  # [S,C]
    eq = scores[:, None, :] == scores[:, :, None]
    idx = np.arange(n)
    lower = idx[:, None] < idx[None, :]  # lower[q,p] = q < p
    tie = (eq & lower[None, :, :]).sum(axis=1)
    return greater + tie


def select_candidate_blocks(logits, compress_lens, topk_blocks, block_size):
    """Official select_candidate_blocks (logits [S, C], compress_lens [S] or int)."""
    seq, width = logits.shape
    pad = (-width) % block_size
    if pad:
        logits = np.concatenate([logits, np.full((seq, pad), -np.inf, np.float32)],
                                axis=1)
    n_blocks = logits.shape[1] // block_size
    blocks = logits.reshape(seq, n_blocks, block_size)
    block_scores = np.max(blocks, axis=-1)
    lens = np.asarray(compress_lens, np.int64).reshape(seq)
    last = (lens - 1) // block_size
    block_ids = np.arange(n_blocks)
    pin = block_ids[None, :] == last[:, None]
    block_scores = np.where(pin, np.float32(np.inf), block_scores)
    keep = np.zeros((seq, n_blocks), bool)
    for s in range(seq):
        chosen = topk_positions(block_scores[s:s + 1, :], topk_blocks)
        for b in chosen:
            if block_scores[s, b] > -np.inf:
                keep[s, b] = True
    mask = np.repeat(keep, block_size, axis=1)
    return mask[:, :width]


# --------------------------------------------------------------------------------------
# Reference model.
# --------------------------------------------------------------------------------------
class EagerReference:
    def __init__(self, facts: dict, weights: dict):
        self.parallel = facts.get("parallel_layout", "none")
        self.facts = facts
        self.cfg = facts["config"]
        self.W = {k: np.asarray(v) for k, v in weights.items()}
        self.eng = facts["engram"]
        self.layers = facts["layer_schedule"]
        self.token_map = np.asarray(self.eng["token_map"], np.int64)
        self.primes = np.asarray(self.eng["primes"], np.int64)          # [2,3,2]
        self.offsets = np.asarray(self.eng["offsets"], np.int64)        # [2,6]
        self.multipliers = np.asarray(self.eng["multipliers"], np.int64)  # [2,4]
        self.engram_layers = list(self.eng["layer_ids"])
        self.max_seq = int(self.cfg["max_seq_len"])
        self.win = int(self.cfg["window_size"])
        self.hc = int(self.cfg["hc_mult"])
        self.dim = int(self.cfg["dim"])
        self.heads = int(self.cfg["n_heads"])
        self.head_dim = int(self.cfg["head_dim"])
        self.rope = int(self.cfg["rope_head_dim"])
        self.ratio = list(self.cfg["compress_ratios"])
        self.idx_topk = int(self.cfg["index_topk"])
        self.idx_heads = int(self.cfg["index_n_heads"])
        self.idx_dim = int(self.cfg["index_head_dim"])
        self.cand_source = int(self.cfg["candidate_source_layer"])
        self.cand_blocks = int(self.cfg["candidate_topk_blocks"])
        self.cand_block = int(self.cfg["candidate_block_size"])
        self.kv_sources = set(self.cfg["kv_source_layers"])
        self.index_sources = set(self.cfg["index_source_layers"])
        self.engram_pad_compressed = int(self.eng["pad_compressed_id"])
        # per-layer RoPE tables (plain for SWA, compressed theta for compressed layers)
        self.cos_plain = self.W["freqs.cos_swa"]
        self.sin_plain = self.W["freqs.sin_swa"]
        self.cos_comp = self.W["freqs.cos_comp"]
        self.sin_comp = self.W["freqs.sin_comp"]

    # -- state ---------------------------------------------------------------------
    def new_state(self):
        layers = {}
        for layer in self.layers:
            i = int(layer["layer"])
            entry = {"ring": np.zeros((1, self.win, self.head_dim), np.float32)}
            ratio = int(layer["compress_ratio"])
            if layer["kv_source"]:
                cap = self.max_seq // ratio
                entry["compress_kv"] = np.zeros((1, cap, self.head_dim), np.float32)
                entry["index_k"] = np.zeros((1, cap, self.idx_dim), np.float32)
                entry["compress_len"] = 0
                if ratio > 1:
                    entry["kv_state"] = np.zeros((1, ratio, self.head_dim), np.float32)
                    entry["score_state"] = np.full((1, ratio, self.head_dim),
                                                   -np.inf, np.float32)
            layers[i] = entry
        return {"layers": layers,
                "engram_cache": np.zeros((1, self.max_seq), np.int64),
                "total": 0}

    # -- Engram --------------------------------------------------------------------
    def engram_hash_ids(self, state, input_ids, start_pos):
        """Official NgramHashState.forward: cached compressed ids + n-gram rolling XOR."""
        batch, seq = input_ids.shape
        compressed = self.token_map[input_ids]
        state["engram_cache"][:batch, start_pos:start_pos + seq] = compressed
        positions = np.arange(start_pos, start_pos + seq) + np.zeros((batch, seq), np.int64)
        cache = state["engram_cache"][:batch]
        tokens = []
        for shift in range(int(self.eng["max_ngram_size"])):
            source = cache[np.arange(batch)[:, None],
                           np.clip(positions - shift, 0, None)]
            blocked = (positions < shift) | (source == -1)  # text-only: no DEAD tokens
            tokens.append(np.where(blocked, self.engram_pad_compressed, source))
        tokens = np.stack(tokens, axis=-1)  # [B,L,max_ngram]
        products = tokens[:, :, None, :] * self.multipliers[None, None, :, :]
        rolling = products[..., 0]
        hashes = []
        for i in range(1, tokens.shape[-1]):
            rolling = np.bitwise_xor(rolling, products[..., i])
            hashes.append(rolling[..., None] % self.primes[:, i - 1][None, None, :, :])
        ids = np.concatenate(hashes, axis=-1) + self.offsets[None, None, :, :]
        return ids, bool(np.array_equal(state["engram_cache"][:batch, start_pos:start_pos + seq],
                                        compressed))

    def engram_tail(self, state):
        total = int(state["total"])
        take = min(3, total)
        tail = np.full((1, 3), self.engram_pad_compressed, np.int64)
        if take:
            tail[0, 3 - take:] = state["engram_cache"][0, total - take:total]
        return tail

    def engram_apply(self, layer_id, h, hash_ids):
        hc, dim = self.hc, self.dim
        table = self.W[f"engram.L{layer_id}.table"]
        emb = table[hash_ids[0]]  # [S, 6, 8]
        seq = emb.shape[0]
        flat = emb.reshape(1, seq, -1)
        kv = linear(flat, self.W[f"engram.L{layer_id}.wkv"])  # [1,S,320]
        key = kv[:, :, :hc * dim].reshape(1, seq, hc, dim)
        value = kv[:, :, hc * dim:]
        weight = (self.W[f"engram.L{layer_id}.q_weight"]
                  * self.W[f"engram.L{layer_id}.k_weight"])  # [4,64]
        eps = float(self.cfg["norm_eps"])
        h32 = h.astype(np.float32)
        h_rstd = 1.0 / np.sqrt(np.mean(h32 * h32, axis=-1, keepdims=True) + np.float32(eps))
        k_rstd = 1.0 / np.sqrt(np.mean(key * key, axis=-1, keepdims=True) + np.float32(eps))
        dot = np.sum(h32 * weight[None, None, :, :] * key, axis=-1, keepdims=True)
        dot = dot * h_rstd * k_rstd * np.float32(dim ** -0.5)
        mag = np.sqrt(np.maximum(np.abs(dot), np.float32(1e-6)))
        signed = np.where(dot >= 0.0, mag, -mag)
        gate = 1.0 / (1.0 + np.exp(-signed))
        out = h32 + gate * value[:, :, None, :]
        return out.astype(np.float32), gate.astype(np.float32)

    # -- compressor / indexer ------------------------------------------------------
    def compressor(self, state, layer, x, start_pos):
        i = int(layer["layer"])
        ratio = int(layer["compress_ratio"])
        entry = state["layers"][i]
        x32 = x.astype(np.float32)
        kv_proj = linear(x32, self.W[f"L{i}.comp.wkv"])  # [S,16]
        if ratio == 1:
            latent = rmsnorm(kv_proj, self.W[f"L{i}.comp.norm"], self.cfg["norm_eps"])
            group_positions = np.arange(start_pos, start_pos + x32.shape[0])
            entry["compress_len"] = start_pos + x32.shape[0]
            return latent, group_positions, entry
        gate_proj = linear(x32, self.W[f"L{i}.comp.wgate"])  # [S,16]
        seq = x32.shape[0]
        if start_pos == 0:
            should = seq >= ratio
            remainder = seq % ratio
            cutoff = seq - remainder
            if remainder:
                entry["kv_state"][0, :remainder] = kv_proj[cutoff:]
                entry["score_state"][0, :remainder] = gate_proj[cutoff:]
            groups = kv_proj[:cutoff].reshape(-1, ratio, self.head_dim)
            gates = gate_proj[:cutoff].reshape(-1, ratio, self.head_dim)
            pooled = np.sum(groups * softmax(gates, axis=1), axis=1)
            group_positions = np.arange(0, cutoff, ratio)
        else:
            should = (start_pos + 1) % ratio == 0
            slot = start_pos % ratio
            entry["kv_state"][0, slot] = kv_proj[0]
            entry["score_state"][0, slot] = gate_proj[0]
            if should:
                pooled = np.sum(entry["kv_state"][0] * softmax(entry["score_state"][0],
                                                               axis=0), axis=0)[None]
                group_positions = np.array([start_pos + 1 - ratio])
            else:
                pooled = None
                group_positions = None
        if not should:
            return None, None, entry
        latent = rmsnorm(pooled, self.W[f"L{i}.comp.norm"], self.cfg["norm_eps"])
        entry["compress_len"] += latent.shape[0]
        return latent, group_positions, entry

    def indexer(self, state, shared, layer, x, qr, start_pos, latent, group_positions):
        i = int(layer["layer"])
        ratio = int(layer["compress_ratio"])
        entry = state["layers"][i]
        seq = x.shape[0]
        end_pos = start_pos + seq
        owns_k = layer["kv_source"]
        if owns_k and latent is not None:
            freqs_positions = group_positions
            k = rmsnorm(linear(latent, self.W[f"L{i}.idx.wk"]),
                        self.W[f"L{i}.idx.k_norm"], self.cfg["norm_eps"])
            k = rope(k, self.cos_comp, self.sin_comp, freqs_positions)
            start = entry["compress_len"] - latent.shape[0]
            entry["index_k"][0, start:start + latent.shape[0]] = k
        q = linear(qr, self.W[f"L{i}.idx.wq_b"]).reshape(seq, self.idx_heads, self.idx_dim)
        q = rope(q, self.cos_comp, self.sin_comp,
                 np.arange(start_pos, end_pos))
        weights = linear(x, self.W[f"L{i}.idx.weights"])
        scale = np.float32((self.idx_dim ** -0.5) * (self.idx_heads ** -0.5))
        index_k = shared["index_k"][0, :end_pos // ratio]
        scores = np.einsum("shd,td->sht", q, index_k)  # [S,heads,C]
        scores = np.maximum(scores, 0.0)
        weighted = scores * weights[:, :, None] * scale
        scores = np.sum(weighted, axis=1)  # [S,C]
        parts = None
        if self.parallel in ("tp", "tp-ep"):
            capacity = shared["index_k"].shape[1]
            parts = tuple(np.pad(heads.sum(axis=1), ((0, 0), (0, capacity - scores.shape[1])))
                          for heads in np.split(weighted, 2, axis=1))
        if start_pos == 0:
            compress_lens = (np.arange(1, seq + 1) // ratio)[:, None]
            mask = np.arange(seq // ratio)[None, :] >= compress_lens
            scores = np.where(mask, -np.inf, scores)
        else:
            compress_lens = end_pos // ratio
        candidates = None
        if i == self.cand_source:
            candidates = select_candidate_blocks(scores, compress_lens,
                                                 self.cand_blocks, self.cand_block)
            shared["candidates"] = candidates
        elif self.cand_source >= 0 and self.cand_source < i:
            scores = np.where(shared["candidates"], scores, -np.inf)
        topk = min(self.idx_topk, end_pos // ratio)
        # deterministic top-k: rank rule then ascending position order
        ranks = topk_rank_map(scores)
        result = np.full((seq, self.idx_topk), -1, np.int64)
        for s in range(seq):
            chosen = np.sort(np.nonzero(ranks[s] < topk)[0])
            lens = (int(compress_lens[s, 0]) if start_pos == 0 else int(compress_lens))
            for j, pos in enumerate(chosen[:self.idx_topk]):
                result[s, j] = int(pos) if int(pos) < lens else -1
        return result, candidates, parts

    # -- attention -----------------------------------------------------------------
    def attention(self, state, shared, layer, x, start_pos):
        i = int(layer["layer"])
        ratio = int(layer["compress_ratio"])
        x = x[0]  # [S,64] (official layer-local shape)
        seq = x.shape[0]
        entry = state["layers"][i]
        qr = rmsnorm(linear(x, self.W[f"L{i}.wq_a"]), self.W[f"L{i}.q_norm"],
                     self.cfg["norm_eps"])
        q = linear(qr, self.W[f"L{i}.wq_b"]).reshape(seq, self.heads, self.head_dim)
        if ratio:
            cos_tab, sin_tab = self.cos_comp, self.sin_comp
        else:
            cos_tab, sin_tab = self.cos_plain, self.sin_plain
        positions = np.arange(start_pos, start_pos + seq)
        q = rope(q, cos_tab, sin_tab, positions)
        kv = rmsnorm(linear(x, self.W[f"L{i}.wkv"]), self.W[f"L{i}.kv_norm"],
                     self.cfg["norm_eps"])
        kv = rope(kv, cos_tab, sin_tab, positions)
        win = self.win
        if start_pos == 0:
            if seq <= win:
                entry["ring"][0, :seq] = kv
            else:
                cutoff = seq % win
                last = kv[-win:]
                entry["ring"][0, cutoff:win] = last[:win - cutoff]
                entry["ring"][0, :cutoff] = last[win - cutoff:]
            window_kv = kv
            end = np.arange(seq)[:, None]
            idxs = ((end - win + 1).clip(0) + np.arange(min(seq, win))[None, :])
            idxs = np.where(idxs > end, -1, idxs)
        else:
            entry["ring"][0, start_pos % win] = kv[0]
            window_kv = entry["ring"][0]
            oldest = start_pos % win + 1
            idxs = np.concatenate([np.arange(oldest, win), np.arange(oldest)])
            idxs = np.where(idxs > start_pos, -1, idxs)[None, :]
        window_pos = self.canonical_window_positions(idxs, start_pos, seq)
        shared["window_pos"] = window_pos
        compress_idx = None
        candidates = None
        rank_parts = {}
        if ratio:
            if layer["kv_source"]:
                latent, group_positions, entry = self.compressor(
                    state, layer, x, start_pos)
                shared["compress_kv"] = entry["compress_kv"]
                shared["index_k"] = entry["index_k"]
                shared["compress_len"] = int(entry["compress_len"])
                if latent is not None:
                    # official Compressor returns the pre-RoPE latent; Attention rotates
                    # it with the compressed-latent theta and then appends to the cache
                    rotated = rope(latent, self.cos_comp, self.sin_comp, group_positions)
                    start = int(entry["compress_len"]) - rotated.shape[0]
                    entry["compress_kv"][0, start:start + rotated.shape[0]] = rotated
            else:
                latent, group_positions = None, None
            if layer["index_source"]:
                compress_idx, candidates, index_parts = self.indexer(
                    state, shared, layer, x, qr, start_pos, latent, group_positions)
                if index_parts is not None:
                    rank_parts["index-score"] = index_parts
                shared["compress_idx"] = compress_idx
                if candidates is not None:
                    shared["candidates"] = candidates
            else:
                compress_idx = shared["compress_idx"]
            kv_all = np.concatenate(
                [window_kv, shared["compress_kv"][0, :shared["compress_len"]]], axis=0)
            offset = window_kv.shape[0]
            idxs_all = np.concatenate([idxs, np.where(compress_idx >= 0,
                                                      compress_idx + offset, -1)], axis=1)
        else:
            kv_all = window_kv
            idxs_all = idxs
        sink = self.W[f"L{i}.attn_sink"].astype(np.float32)
        out = self.sparse_attn(q, kv_all, sink, idxs_all)
        out = rope(out, cos_tab, sin_tab, positions, inverse=True)
        groups = out.reshape(seq, self.cfg["o_groups"], -1)
        wo_a = self.W[f"L{i}.wo_a"]  # [2, 32, 8]
        grouped = np.einsum("sgd,gdr->sgr", groups, wo_a)
        flat = grouped.reshape(seq, -1)
        attn_out = linear(flat, self.W[f"L{i}.wo_b"])  # [S,64]
        if self.parallel in ("tp", "tp-ep"):
            offset = flat.shape[1] // 2
            weight = self.W[f"L{i}.wo_b"]
            rank_parts["attention"] = (linear(flat[:, :offset], weight[:offset])[None, :, :],
                                       linear(flat[:, offset:], weight[offset:])[None, :, :])
        return attn_out[None, :, :].astype(np.float32), dict(
            compress_idx=compress_idx,
            window_pos=window_pos,
            candidates=candidates,
            compress_len=shared.get("compress_len"),
            q_rope=q[None, :, :, :].astype(np.float32),
            kv_rope=kv[None, :, :].astype(np.float32),
            attn_o=out[None, :, :, :].astype(np.float32),
            attn_out=attn_out[None, :, :].astype(np.float32),
            rank_parts=rank_parts,
        )

    def sparse_attn(self, q, kv, sink, idxs):
        """Official sparse_attn equivalent: masked window + compressed slots + sink logit.

        frozen assumption: the attention sink contributes one extra zero-value key whose
        logit is the learned per-head sink value (kernel.py body is unavailable locally).
        """
        seq, heads, head_dim = q.shape
        scale = np.float32(head_dim ** -0.5)
        out = np.zeros((seq, heads, head_dim), np.float32)
        for s in range(seq):
            valid = [int(t) for t in idxs[s] if 0 <= int(t) < kv.shape[0]]
            if not valid:
                keys = np.zeros((0, head_dim), np.float32)
            else:
                keys = kv[valid]
            scores = np.matmul(q[s], keys.T) * scale  # [heads, k]
            scores = np.concatenate([scores, sink[:, None]], axis=1)
            probs = softmax(scores, axis=-1)
            values = np.concatenate([keys, np.zeros((1, head_dim), np.float32)], axis=0)
            out[s] = np.sum(probs[:, :, None] * values[None, :, :], axis=1)
        return out

    def canonical_window_positions(self, idxs, start_pos, seq):
        """Logical token positions of the window slots, valid ascending then -1 pads."""
        out = np.full((seq, self.win), -1, np.int64)
        for s in range(seq):
            slots = [int(t) for t in idxs[s] if int(t) >= 0]
            if start_pos == 0:
                positions = sorted(slots)
            else:
                positions = sorted(start_pos - ((start_pos - slot) % self.win)
                                   for slot in slots)
            for j, p in enumerate(positions[:self.win]):
                out[s, j] = p
        return out

    # -- mHC / MoE / block ---------------------------------------------------------
    def hc_mixes(self, layer_index, x, tag):
        hc, dim = self.hc, self.dim
        seq = x.shape[1]
        flat = x.reshape(1, seq, hc * dim).astype(np.float32)
        rstd = 1.0 / np.sqrt(np.mean(flat * flat, axis=-1, keepdims=True)
                             + np.float32(self.cfg["hc_eps"]))
        mixes = linear(flat, self.W[f"L{layer_index}.hc_{tag}_fn"]) * rstd  # [1,S,24]
        scale = self.W[f"L{layer_index}.hc_{tag}_scale"].astype(np.float32)
        base = self.W[f"L{layer_index}.hc_{tag}_base"].astype(np.float32)
        pre = 1.0 / (1.0 + np.exp(-(mixes[:, :, 0:hc] * scale[0] + base[None, None, 0:hc])))
        post = 1.0 / (1.0 + np.exp(-(mixes[:, :, hc:2 * hc] * scale[1]
                                     + base[None, None, hc:2 * hc])))
        comb_logits = (mixes[:, :, 2 * hc:] * scale[2]
                       + base[None, None, 2 * hc:]).reshape(1, seq, hc, hc)
        matrix = softmax(comb_logits, axis=-1)
        for _ in range(int(self.cfg["hc_sinkhorn_iters"])):
            matrix = matrix / np.sum(matrix, axis=2, keepdims=True)
            matrix = matrix / np.sum(matrix, axis=3, keepdims=True)
        return pre.astype(np.float32), post.astype(np.float32), matrix.astype(np.float32)

    def hc_pre(self, x, pre_mix):
        return np.sum(pre_mix[:, :, :, None] * x, axis=2).astype(np.float32)

    def hc_post(self, x, residual, post, comb):
        head = post[:, :, :, None] * x[:, :, None, :]
        mixed = np.sum(comb[:, :, :, :, None] * residual[:, :, None, :, :], axis=2)
        return (head + mixed).astype(np.float32)

    def moe(self, layer_index, x):
        seq = x.shape[1]
        x2 = x.reshape(-1, self.dim).astype(np.float32)
        eps = np.float32(1e-20)
        scores = linear(x2, self.W[f"L{layer_index}.gate_w"])
        scores = np.sqrt(np.log1p(np.exp(scores.astype(np.float32))))
        selection = scores + self.W[f"L{layer_index}.gate_b"][None, :]
        chosen = []
        used = np.zeros(scores.shape, bool)
        for _ in range(int(self.cfg["n_activated_experts"])):
            masked = np.where(used, -np.inf, selection)
            idx = np.argmax(masked, axis=-1)  # first occurrence = frozen tie rule
            chosen.append(idx)
            used[np.arange(seq), idx] = True
        idx = np.stack(chosen, axis=1)  # [S,2]
        weights = np.take_along_axis(scores, idx, axis=1)
        if self.cfg["norm_topk_prob"] and self.cfg["n_activated_experts"] > 1:
            weights = weights / (weights.sum(axis=-1, keepdims=True) + eps)
        weights = weights * np.float32(self.cfg["route_scale"])
        expert_outs = np.zeros((seq, self.cfg["n_routed_experts"], self.dim), np.float32)
        limit = np.float32(self.cfg["swiglu_limit"])
        for e in range(self.cfg["n_routed_experts"]):
            gate = linear(x2, self.W[f"L{layer_index}.moe.e{e}.w1"])
            up = linear(x2, self.W[f"L{layer_index}.moe.e{e}.w3"])
            up = np.clip(up, -limit, limit)
            gate = np.minimum(gate, limit)
            expert_outs[:, e, :] = linear(silu(gate) * up,
                                          self.W[f"L{layer_index}.moe.e{e}.w2"])
        gathered = np.take_along_axis(expert_outs,
                                      idx[:, :, None] * np.ones((1, 1, self.dim), np.int64),
                                      axis=1)
        weighted = gathered * weights[:, :, None]
        routed = np.sum(weighted, axis=1)
        shared_gate = linear(x2, self.W[f"L{layer_index}.moe.shared.w1"])
        shared_up = linear(x2, self.W[f"L{layer_index}.moe.shared.w3"])
        shared_up = np.clip(shared_up, -limit, limit)
        shared_gate = np.minimum(shared_gate, limit)
        activated = silu(shared_gate) * shared_up
        projection = self.W[f"L{layer_index}.moe.shared.w2"]
        shared = linear(activated, projection)
        parts = {}
        if self.parallel in ("tp", "tp-ep"):
            middle = activated.shape[1] // 2
            parts["shared-expert"] = (linear(activated[:, :middle], projection[:middle]),
                                      linear(activated[:, middle:], projection[middle:]))
        if self.parallel in ("ep", "tp-ep"):
            middle = expert_outs.shape[1] // 2
            parts["routed-experts"] = tuple(np.where(mask[:, :, None], weighted, 0).sum(axis=1)
                                            for mask in (idx < middle, idx >= middle))
        out = routed + shared
        return out.reshape(1, seq, self.dim).astype(np.float32), idx, weights, parts

    def block(self, state, shared, layer, h, pre_mix, start_pos):
        i = int(layer["layer"])
        residual = h
        attn_pre, attn_post, attn_comb = self.hc_mixes(i, h, "attn")
        x = rmsnorm(self.hc_pre(h, pre_mix), self.W[f"L{i}.attn_norm"],
                    self.cfg["norm_eps"])
        attn_out, attn_info = self.attention(state, shared, layer, x, start_pos)
        x = self.hc_post(attn_out, residual, attn_post, attn_comb)
        residual = x
        ffn_pre, ffn_post, ffn_comb = self.hc_mixes(i, x, "ffn")
        x = rmsnorm(self.hc_pre(x, attn_pre), self.W[f"L{i}.ffn_norm"],
                    self.cfg["norm_eps"])
        x, moe_idx, moe_weights, parts = self.moe(i, x)
        attn_info["rank_parts"].update(parts)
        x = self.hc_post(x, residual, ffn_post, ffn_comb)
        return x, ffn_pre, attn_info, moe_idx, moe_weights

    # -- forward -------------------------------------------------------------------
    def forward(self, state, input_ids, start_pos):
        ids = np.asarray(input_ids, np.int64)
        if ids.ndim == 1:
            ids = ids[None, :]
        seq = ids.shape[1]
        hashes, cache_ok = self.engram_hash_ids(state, ids, start_pos)
        h = self.W["embed"][ids]  # [1,S,64]
        h = np.repeat(h[:, :, None, :], self.hc, axis=2).astype(np.float32)
        pre_mix = np.zeros((1, seq, self.hc), np.float32)
        pre_mix[..., 0] = 1.0
        shared = {}
        record = {"layers": {}, "engram": {}}
        boundary = {}
        self.engram_cache_ok = cache_ok
        for layer in self.layers:
            i = int(layer["layer"])
            if i in self.engram_layers:
                layer_pos = self.engram_layers.index(i)
                h, gate = self.engram_apply(i, h, hashes[:, :, layer_pos, :])
                record["engram"][i] = {
                    "hash_ids": hashes[:, :, layer_pos, :].astype(np.int64),
                    "gate": gate,
                }
            h, pre_mix, attn_info, moe_idx, moe_weights = self.block(
                state, shared, layer, h, pre_mix, start_pos)
            record["layers"][i] = {
                "h_out": h.copy(),
                "pre_mix_out": pre_mix.copy(),
                "window_pos": attn_info["window_pos"].astype(np.int64),
                "compress_idx": (attn_info["compress_idx"].astype(np.int64)
                                 if attn_info["compress_idx"] is not None else None),
                "compress_len": attn_info["compress_len"],
                "moe_experts": moe_idx.astype(np.int64),
                "moe_weights": moe_weights.astype(np.float32),
                "q_rope": attn_info["q_rope"],
                "kv_rope": attn_info["kv_rope"],
                "attn_o": attn_info["attn_o"],
                "attn_out": attn_info["attn_out"],
                "rank_parts": attn_info["rank_parts"],
            }
            if attn_info.get("candidates") is not None:
                record["layers"][i]["candidates"] = attn_info["candidates"]
            elif i == self.cand_source:
                record["layers"][i]["candidates"] = shared.get("candidates")
            if i == 3:
                boundary["h"] = h.copy()
                boundary["pre_mix"] = pre_mix.copy()
        logits = linear(rmsnorm(self.hc_pre(h, pre_mix), self.W["final_norm"],
                                self.cfg["norm_eps"]), self.W["head"])  # [1,S,64]
        state["total"] = start_pos + seq
        record["logits"] = logits.astype(np.float32)
        record["boundary"] = boundary
        record["states"] = self.snapshot(state)
        record["engram_tail"] = self.engram_tail(state)
        return record

    def snapshot(self, state):
        snap = {"layers": {}, "engram_tail": self.engram_tail(state)}
        for i, entry in state["layers"].items():
            item = {"window_kv": entry["ring"].copy(),
                    "window_cursor": np.array([state["total"]], np.int64)}
            if "compress_kv" in entry:
                item["compress_kv"] = entry["compress_kv"].copy()
                item["index_k"] = entry["index_k"].copy()
                item["compress_len"] = np.array([entry["compress_len"]], np.int64)
                if "kv_state" in entry:
                    item["kv_state"] = entry["kv_state"].copy()
                    item["score_state"] = entry["score_state"].copy()
            snap["layers"][i] = item
        return snap

    # -- generation ----------------------------------------------------------------
    def generate(self, case_name, prompt, num_decode_steps, stop_on_eos=True):
        state = self.new_state()
        steps = []
        generated = []
        input_ids = list(prompt)
        start_pos = 0
        for k in range(1 + num_decode_steps):
            ids = np.asarray([input_ids], np.int64)
            rec = self.forward(state, ids, start_pos)
            logits_last = rec["logits"][0, -1]
            token = int(np.argmax(logits_last))
            generated.append(token)
            steps.append({
                "step": k,
                "kind": "prefill" if k == 0 else "decode",
                "start_pos": start_pos,
                "input_ids": list(input_ids),
                "next_token": token,
                "logits_best": float(np.max(logits_last)),
                "record": rec,
            })
            if stop_on_eos and token == int(self.cfg["eos_token_id"]):
                break
            start_pos += len(input_ids)
            input_ids = [token]
        return {"case": case_name, "prompt": list(prompt),
                "steps": steps, "tokens": generated}


def collect_reference_outputs(cases, max_seq):
    """Flatten the reference records into the npz dictionary + expected metadata."""
    arrays = {}
    metadata = {"cases": {}, "schema": "ndnsf.spec272.deepseek_v41_toy.reference/1",
                "_max_seq": int(max_seq)}
    for gen in cases:
        case = gen["case"]
        meta_steps = []
        for step in gen["steps"]:
            prefix = f"{case}.step{step['step']}"
            rec = step["record"]
            arrays[f"{prefix}.logits"] = rec["logits"]
            arrays[f"{prefix}.boundary.h"] = rec["boundary"]["h"]
            arrays[f"{prefix}.boundary.pre_mix"] = rec["boundary"]["pre_mix"]
            arrays[f"{prefix}.engram_tail"] = rec["engram_tail"]
            max_seq = int(max_seq)
            for i, layer_rec in rec["layers"].items():
                base = f"{prefix}.layer{i}"
                arrays[f"{base}.h_out"] = layer_rec["h_out"]
                arrays[f"{base}.pre_mix_out"] = layer_rec["pre_mix_out"]
                arrays[f"{base}.window_pos"] = layer_rec["window_pos"][None, :, :]
                arrays[f"{base}.moe_experts"] = layer_rec["moe_experts"][None, :, :]
                arrays[f"{base}.moe_weights"] = layer_rec["moe_weights"][None, :, :]
                arrays[f"{base}.q_rope"] = layer_rec["q_rope"]
                arrays[f"{base}.kv_rope"] = layer_rec["kv_rope"]
                arrays[f"{base}.attn_o"] = layer_rec["attn_o"]
                arrays[f"{base}.attn_out"] = layer_rec["attn_out"]
                for phase, (rank0, rank1) in layer_rec["rank_parts"].items():
                    arrays[f"{base}.rank.{phase}.0"] = rank0
                    arrays[f"{base}.rank.{phase}.1"] = rank1
                    arrays[f"{base}.rank.{phase}.sum"] = rank0 + rank1
                if layer_rec["compress_idx"] is not None:
                    arrays[f"{base}.compress_idx"] = layer_rec["compress_idx"][None, :, :]
                    arrays[f"{base}.compress_len"] = np.array(
                        [int(layer_rec["compress_len"])], np.int64)
                if layer_rec.get("candidates") is not None:
                    cand = np.asarray(layer_rec["candidates"], bool)
                    canvas = np.zeros((1, cand.shape[0], max_seq), bool)
                    canvas[0, :, :cand.shape[1]] = cand
                    arrays[f"{base}.candidates"] = canvas
            for i, eng_rec in rec["engram"].items():
                gate = np.asarray(eng_rec["gate"], np.float32)
                arrays[f"{prefix}.engram{i}.hash_ids"] = eng_rec["hash_ids"]
                arrays[f"{prefix}.engram{i}.gate"] = gate.reshape(gate.shape[:3])
            for i, snap in rec["states"]["layers"].items():
                base = f"{prefix}.state{i}"
                for name, value in snap.items():
                    arrays[f"{base}.{name}"] = value
            meta_steps.append({
                "step": step["step"], "kind": step["kind"],
                "start_pos": step["start_pos"], "input_ids": step["input_ids"],
                "next_token": step["next_token"],
                "source": "eager_reference.py",
            })
        metadata["cases"][case] = {
            "prompt": gen["prompt"],
            "tokens": gen["tokens"],
            "steps": meta_steps,
            "num_outputs": len(gen["tokens"]),
        }
    return arrays, metadata


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generated", type=Path, default=DEFAULT_GENERATED)
    parser.add_argument("--out", type=Path, default=None,
                        help="output prefix (default: <generated>/reference)")
    args = parser.parse_args(argv)
    gen_dir = args.generated
    facts = json.loads((gen_dir / "facts.json").read_text())
    weights = dict(np.load(gen_dir / "weights.npz"))
    ref = EagerReference(facts, weights)

    cases = []
    main_tokens = facts["tokens"]
    cases.append(ref.generate("main", main_tokens["prompt"],
                              int(main_tokens["num_decode_steps"])))
    cases.append(ref.generate("short", main_tokens["short_prompt"],
                              int(main_tokens["short_num_decode_steps"])))
    for gen in cases:
        if int(facts["tokens"]["eos_token_id"]) in gen["tokens"]:
            raise SystemExit(f"frozen stop policy violated: EOS produced in {gen['case']}")

    arrays, metadata = collect_reference_outputs(cases, int(facts["config"]["max_seq_len"]))
    npz_path = (args.out or (gen_dir / "reference")) .with_suffix(".npz")
    json_path = (args.out or (gen_dir / "reference_expected")).with_suffix(".json")
    np.savez(npz_path, **arrays)
    metadata["dtype_shapes"] = {k: {"dtype": str(v.dtype), "shape": list(v.shape)}
                                for k, v in arrays.items()}
    json_path.write_text(json.dumps(metadata, indent=2, sort_keys=True) + "\n")
    print(json.dumps({
        "ok": True,
        "cases": {case: {"tokens": [s["next_token"] for s in cases[idx]["steps"]]}
                  for idx, case in enumerate(["main", "short"])},
        "main_tokens": cases[0]["tokens"],
        "short_tokens": cases[1]["tokens"],
        "num_arrays": len(arrays),
        "npz": str(npz_path),
        "json": str(json_path),
    }, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
