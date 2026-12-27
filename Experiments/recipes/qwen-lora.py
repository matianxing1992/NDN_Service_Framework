#!/usr/bin/env python3
"""Offline Qwen3 routing corpus, numerical oracle and deployment export for Spec 294."""
from __future__ import annotations

import argparse
import hashlib
from importlib import import_module
import json
from pathlib import Path
import resource
import shutil
import subprocess
import sys
import tempfile
import time
import unicodedata

import numpy as np
import onnx

from qwen_lora_graph import BLOCK_TOKENS, load_frozen, write_graphs

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from model_assets import file_digest, read_json, validate_manifest

MODEL = read_json(HERE / "qwen3-0.6b-int4.json")
CORPUS = HERE / "qwen-lora-routing.json"
PAIRS = HERE / "qwen-lora-pairs.json"
TRAIN_PAIRS = HERE / "qwen-lora-pairs-train.json"
TEST_PAIRS = HERE / "qwen-lora-pairs-test.json"
AUDIT_PAIRS = HERE / "qwen-lora-pairs-audit.json"
TARGET = "model.layers.27.mlp.down_proj"
UP_TARGET = "model.layers.27.mlp.up_proj"
PREV_TARGET = "model.layers.26.mlp.down_proj"
BLOCK_SCHEMA = "qwen-two-block-lora-v1"
BLOCK_ADAM_EPSILON = 1e-4
LOCAL_STEPS = (1, 2, 4, 8, 16, 32)
PARTITIONS = ("balanced", "mild", "severe", "unequal")
PARTITION_SEED = 294
INTERVAL_RATES = (0.001, 0.003, 0.01)
SGD_RATE = 0.003  # Frozen on the T029 validation split before varying the interval.
DOWN_SCHEMA = "qwen-down-lora-v1"
UP_DOWN_SCHEMA = "qwen-up-down-lora-v1"
FACTORS = {
    "A": (TARGET, "A", [2, 3072]),
    "B": (TARGET, "B", [1024, 2]),
    "upA": (UP_TARGET, "A", [2, 1024]),
    "upB": (UP_TARGET, "B", [3072, 2]),
    "prevA": (PREV_TARGET, "A", [2, 3072]),
    "prevB": (PREV_TARGET, "B", [1024, 2]),
}
LAYOUTS = {
    DOWN_SCHEMA: ("A", "B"),
    UP_DOWN_SCHEMA: ("A", "B", "upA", "upB"),
    BLOCK_SCHEMA: ("A", "B", "prevA", "prevB"),
}
CODES = "ABCD"
SERVICES = ["翻译", "摘要", "文字识别", "目标检测"]
PROMPT = ("<|im_start|>system\n你是服务路由器。根据请求选择服务，只输出服务代码 A、B、C 或 D。"
          "<|im_end|>\n<|im_start|>user\n{}<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\n")
MAPPING = "，".join(f"{code} 表示{service}" for code, service in zip(CODES, SERVICES)) + "。"
MAPPED_PROMPT = PROMPT.replace("<|im_end|>", MAPPING + "<|im_end|>", 1)


def save(path, value):
    with path.open("x", encoding="utf-8") as stream:
        json.dump(value, stream, ensure_ascii=False, allow_nan=False, separators=(",", ":"))
        stream.write("\n")


def corpus():
    tables = read_json(CORPUS)
    splits = {}
    seen = set()
    for split, count in (("train", 32), ("validation", 6), ("test", 8)):
        rows = []
        for label, code in enumerate(CODES):
            texts = tables[split][code]
            if len(texts) != count:
                raise ValueError("unbalanced routing corpus")
            for text in texts:
                if not text.strip() or text.strip() in seen:
                    raise ValueError("empty or repeated request across routing splits")
                seen.add(text.strip())
                rows.append((text, label))
        splits[split] = rows
    return splits


def normalized(text):
    return "".join(c for c in unicodedata.normalize("NFKC", text).casefold() if c.isalnum())


def paired_examples(path, seen):
    tables = read_json(path)
    expected = 32 if path == TRAIN_PAIRS else 16
    if set(tables) != {"AB", "CD"}:
        raise ValueError("unexpected routing pair groups")
    rows = []
    for group in ("AB", "CD"):
        if len(tables[group]) != expected:
            raise ValueError(f"expected {expected} scenes per routing pair group in {path}")
        for pair in tables[group]:
            if not isinstance(pair, list) or len(pair) != 2:
                raise ValueError("each scene needs two requests")
            for text, code in zip(pair, group):
                key = normalized(text)
                if not key or key in seen:
                    raise ValueError("empty or repeated request in routing pairs")
                seen.add(key)
                rows.append((text, CODES.index(code)))
    return rows


def pair_splits():
    seen = {normalized(text) for split in corpus().values() for text, _ in split}
    return {path: paired_examples(path, seen)
            for path in (PAIRS, TRAIN_PAIRS, TEST_PAIRS, AUDIT_PAIRS)}


def forward(args, examples, *, features=False, adapter=None, prompt=PROMPT):
    with tempfile.TemporaryDirectory() as temporary:
        inputs = Path(temporary) / "input.json"
        outputs = Path(temporary) / "output.json"
        requests = [{"id": str(i), "prompt": prompt.format(text)}
                    for i, (text, _) in enumerate(examples)]
        save(inputs, requests)
        command = [args.forward, "--asset-root", args.asset_root, "--input", inputs,
                   "--output", outputs]
        if features:
            command.append("--features")
            if args.up_down:
                command.append("--up-down")
            if args.two_blocks:
                command.append("--two-blocks")
        if adapter:
            command.extend(["--adapter", adapter])
        subprocess.run(command, check=True, timeout=900)
        result = read_json(outputs, (512 if features and args.two_blocks else 64) << 20)
        if (result["token_ids"] != [32, 33, 34, 35] or
                [r["id"] for r in result["rows"]] != [r["id"] for r in requests]):
            raise ValueError("Qwen label token or sample order mismatch")
        return result["rows"]


def accuracy(logits, y):
    return float(np.mean(logits.argmax(axis=1) == y))


def losses(logits, y):
    return np.logaddexp.reduce(logits, axis=1) - logits[np.arange(len(y)), y]


def checked_error(observed, expected, atol=1e-3, rtol=1e-3):
    actual = np.asarray(observed, dtype=np.float64)
    expected = np.asarray(expected, dtype=np.float64)
    if actual.shape != expected.shape or not np.isfinite(actual).all():
        raise ValueError("invalid tensor shape or value")
    np.testing.assert_allclose(actual, expected, atol=atol, rtol=rtol, equal_nan=False)
    return float(np.max(np.abs(actual - expected)))


def unpack(weights, scales):
    """Decode Q4 bytes independently of the graph's lookup table."""
    values = np.empty((*weights.shape[:2], 32), dtype=np.float64)
    values[..., ::2] = weights % 16
    values[..., 1::2] = weights // 16
    values -= 8
    values *= scales.reshape(*weights.shape[:2], 1)
    return values.reshape(len(weights), -1)


class Reference:
    """Double-precision oracle for one or two adjacent MLP projections."""

    def __init__(self, root, examples, rows, up_down=False):
        self.schema = UP_DOWN_SCHEMA if up_down else DOWN_SCHEMA
        frozen = load_frozen(root, up_down)
        self.projection = frozen["head"].astype(np.float64) * frozen["norm"]
        self.y = np.array([label for _, label in examples])
        features = np.array([r["x"] for r in rows], dtype=np.float64)
        down = np.array([r["down"] for r in rows], dtype=np.float64)
        if up_down:
            self.x, self.gate, self.h = np.split(features, [1024, 4096], axis=1)
            self.up = self.x @ unpack(frozen["upWq"], frozen["upScales"]).T
            self.weight = unpack(frozen["Wq"], frozen["scales"])
            base_down = (self.gate * self.up) @ self.weight.T
            self.down_error = checked_error(base_down, down)
            self.z0 = self.h + base_down
        else:
            self.x = features[:, :3072]
            self.z0 = features[:, 3072:] + down
        self.base = self.z0 / np.sqrt(np.mean(self.z0**2, axis=1, keepdims=True) + 1e-6)
        self.base = self.base @ self.projection.T
        self.split_error = checked_error(self.base, [r["logits"] for r in rows])

    def compute(self, index, a, b, up_a=None, up_b=None, *, omit_adapter_gradient=False):
        if self.schema == UP_DOWN_SCHEMA:
            x = self.x[index]
            up_low = x @ up_a.T
            u = self.gate[index] * (self.up[index] + 2 * up_low @ up_b.T)
            # Materialize the effective weight only in the independent FP64 oracle.
            weight = self.weight + 2 * b @ a
            z = self.h[index] + u @ weight.T
        else:
            u = self.x[index]
            z = self.z0[index] + 2 * (u @ a.T) @ b.T
        inv = 1 / np.sqrt(np.mean(z*z, axis=1, keepdims=True) + 1e-6)
        logits = (inv * z) @ self.projection.T
        p = np.exp(logits - np.logaddexp.reduce(logits, axis=1, keepdims=True))
        p[np.arange(len(p)), self.y[index]] -= 1
        g = (p @ self.projection) / len(p)
        dz = inv * (g - z * inv**2 * np.mean(g*z, axis=1, keepdims=True))
        gradients = (2 * (dz @ b).T @ u, 2 * dz.T @ (u @ a.T))
        if self.schema == UP_DOWN_SCHEMA:
            du = dz @ (self.weight if omit_adapter_gradient else weight)
            d_up = self.gate[index] * du
            gradients += (2 * (d_up @ up_b).T @ x, 2 * d_up.T @ up_low)
        return logits, gradients

    def check_gradient(self, batch, parameters):
        _, gradients = self.compute(batch, *parameters)
        errors = {}
        if self.schema != DOWN_SCHEMA:
            _, incomplete = self.compute(batch, *parameters, omit_adapter_gradient=True)
        for i, (name, matrix, grad) in enumerate(zip(LAYOUTS[self.schema], parameters, gradients)):
            index = np.unravel_index(np.argmax(np.abs(grad)), grad.shape)
            saved = matrix[index]
            samples = []
            for delta in (1e-6, -1e-6):
                matrix[index] = saved + delta
                logits, _ = self.compute(batch, *parameters)
                samples.append(losses(logits, self.y[batch]).mean())
            matrix[index] = saved
            numeric = (samples[0] - samples[1]) / 2e-6
            if abs(numeric) < 1e-9:
                raise ValueError("uninformative finite difference")
            errors[name] = checked_error(grad[index], numeric, 1e-7, 1e-5)
            if i >= 2:
                gap = abs(incomplete[i][index] - numeric)
                if gap <= 1e-7 + 1e-5 * abs(numeric):
                    raise ValueError(f"finite difference missed incomplete gradient for {name}")
                suffix = "_omitted_prefix_gap" if self.schema == BLOCK_SCHEMA else "_omitted_down_gap"
                errors[name + suffix] = gap
        return errors


def rms(x, gain):
    return x * gain / np.sqrt(np.mean(x*x, axis=-1, keepdims=True) + 1e-6)


def rms_backward(x, gain, dy):
    inv = 1 / np.sqrt(np.mean(x*x, axis=-1, keepdims=True) + 1e-6)
    unit = inv * x
    return inv * (dy * gain - unit * np.mean(unit * dy * gain, axis=-1, keepdims=True))


def rotate(x, cos, sin):
    left, right = np.split(x, 2, axis=-1)
    return np.concatenate((left * cos - right * sin, right * cos + left * sin), axis=-1)


class BlockReference(Reference):
    """FP64 oracle with one group per KV head and two query heads per group."""

    schema = BLOCK_SCHEMA

    def __init__(self, root, examples, rows, *, check_from=0):
        self.y = np.array([label for _, label in examples])
        frozen = load_frozen(root, two_blocks=True)
        self.w = {key: val.astype(np.float64) for key, val in frozen.items()
                  if not key.endswith(("Wq", "Scales", "scales"))}
        for key in ("prev", "prevUp", "prevGate", "q", "k", "v", "o", "gate", "up", ""):
            self.w[key or "down"] = unpack(frozen[key + "Wq"],
                                           frozen[key + "Scales" if key else "scales"])
        features = np.asarray([r["x"] for r in rows], dtype=np.float64)
        self.length = features[:, -1].astype(np.int64)
        if (not np.array_equal(self.length, features[:, -1]) or
                not np.all((self.length >= 1) & (self.length <= BLOCK_TOKENS))):
            raise ValueError("invalid Qwen sequence length")
        residual = features[:, :-1].reshape(len(rows), BLOCK_TOKENS, 1024)
        if np.any(residual[np.arange(BLOCK_TOKENS) >= self.length[:, None]]):
            raise ValueError("expected zero-padded residuals")

        # Cache only terms independent of both adapters in the offline oracle.
        w = self.w
        x = rms(residual, w["prevNorm"])
        gate = x @ w["prevGate"].T
        self.u = (gate / (1 + np.exp(-gate))) * (x @ w["prevUp"].T)
        self.h = residual + self.u @ w["prev"].T
        zero = [np.zeros(FACTORS[name][2]) for name in LAYOUTS[self.schema]]
        self.base, _ = self.compute(slice(None), *zero, forward_only=True)
        self.split_error = checked_error(self.base[check_from:],
                                         [r["logits"] for r in rows[check_from:]])

    def compute(self, index, a, b, prev_a, prev_b, *, omit_adapter_gradient=False,
                forward_only=False):
        w, u = self.w, self.u[index]
        size = len(u)
        last = (np.arange(size), self.length[index] - 1)
        h = self.h[index] + 2 * (u @ prev_a.T) @ prev_b.T
        x = rms(h, w["inputNorm"])
        q = (x[last] @ w["q"].T).reshape(size, 8, 2, 128)
        k = (x @ w["k"].T).reshape(size, BLOCK_TOKENS, 8, 128)
        v = (x @ w["v"].T).reshape(k.shape)
        cos, sin = w["cos"][:, None, :], w["sin"][:, None, :]
        qc, qs = cos[last[1], None], sin[last[1], None]
        qr = rotate(rms(q, w["qNorm"]), qc, qs)
        kr = rotate(rms(k, w["kNorm"]), cos, sin)
        scores = np.einsum("bgqd,btgd->bgqt", qr, kr) / np.sqrt(128)
        scores = np.where(np.arange(BLOCK_TOKENS) <= last[1][:, None, None, None], scores, -np.inf)
        attn = np.exp(scores - np.logaddexp.reduce(scores, axis=-1, keepdims=True))
        context = np.einsum("bgqt,btgd->bgqd", attn, v)
        residual = h[last] + context.reshape(size, -1) @ w["o"].T
        mlp = rms(residual, w["postNorm"])
        gate, up = mlp @ w["gate"].T, mlp @ w["up"].T
        sigmoid = 1 / (1 + np.exp(-gate))
        active = gate * sigmoid
        product = active * up
        down = w["down"] + 2 * b @ a
        z = residual + product @ down.T
        logits = rms(z, w["norm"]) @ w["head"].T
        if forward_only:
            return logits, ()

        p = np.exp(logits - np.logaddexp.reduce(logits, axis=1, keepdims=True))
        p[last[0], self.y[index]] -= 1
        dz = rms_backward(z, w["norm"], (p @ w["head"]) / size)
        du = dz @ down
        dgate = du * up * (sigmoid + active * (1 - sigmoid))
        dmlp = dgate @ w["gate"] + (du * active) @ w["up"]
        dr = dz + rms_backward(residual, w["postNorm"], dmlp)
        dc = (dr @ w["o"]).reshape(q.shape)
        dv = np.einsum("bgqt,bgqd->btgd", attn, dc)
        dp = np.einsum("bgqd,btgd->bgqt", dc, v)
        ds = attn * (dp - (dp * attn).sum(axis=-1, keepdims=True)) / np.sqrt(128)
        dqr = np.einsum("bgqt,btgd->bgqd", ds, kr)
        dkr = np.einsum("bgqt,bgqd->btgd", ds, qr)
        dq = rms_backward(q, w["qNorm"], rotate(dqr, qc, -qs))
        dk = rms_backward(k, w["kNorm"], rotate(dkr, cos, -sin))
        dx = dk.reshape(x.shape) @ w["k"] + dv.reshape(x.shape) @ w["v"]
        dx[last] += dq.reshape(size, -1) @ w["q"]
        dh = rms_backward(h, w["inputNorm"], dx)
        dh[last] += dr
        if omit_adapter_gradient:
            # Negative control omits the earlier positions reached through K and V.
            dh[np.arange(BLOCK_TOKENS) < last[1][:, None]] = 0
        dh, u = dh.reshape(-1, 1024), u.reshape(-1, 3072)
        return logits, (2 * (dz @ b).T @ product, 2 * dz.T @ (product @ a.T),
                        2 * (dh @ prev_b).T @ u, 2 * dh.T @ (u @ prev_a.T))


def factors(schema, parameters):
    return {name: value.ravel().tolist() for name, value in zip(LAYOUTS[schema], parameters)}


def grouped_schedule(rng, labels):
    """Alternate one original batch and one batch of intact AB and CD scenes per step."""
    original = labels[:len(labels) // 2]
    by_class = [rng.permutation(np.flatnonzero(original == i)) for i in range(4)]
    singles = np.stack(by_class, axis=1)
    scenes = np.arange(len(original), len(labels)).reshape(2, -1, 2)
    pairs = np.concatenate([rng.permutation(group) for group in scenes], axis=1)
    if not np.all(labels[pairs] == np.arange(4)):
        raise ValueError("paired training rows must be ordered AB then CD by scene")
    batches = np.stack([singles, pairs], axis=1)
    batches[1::2] = batches[1::2, ::-1].copy()
    return batches


def adamw_step(weights, gradients, m, v, step, rate, epsilon):
    """Advance a zero-decay AdamW reference by one bias-corrected step."""
    for i, g in enumerate(gradients):
        m[i] = 0.9 * m[i] + 0.1 * g
        v[i] = 0.999 * v[i] + 0.001 * g**2
        update = m[i] / (1 - 0.9**step) / (np.sqrt(v[i] / (1 - 0.999**step)) + epsilon)
        weights[i] -= rate * update


def select(oracle, size, paired, global_batch=8):
    """Compare learning rates on the exact microbatch order used by the Providers."""
    rng = np.random.default_rng(294)
    scale = 3072**-0.5
    initial = (rng.uniform(-scale, scale, (2, 3072)).astype(np.float32).astype(np.float64),
               np.zeros((1024, 2)))
    if paired == "grouped":
        schedule = grouped_schedule(rng, oracle.y[:size])
        # Keep the same four-row microbatches and the same RNG state for initialization.
        schedule = schedule.reshape(-1, global_batch // 4, 4)
    else:
        # Split each class once between Providers. Shuffle within each shard per epoch.
        classes = [rng.permutation(np.where(oracle.y[:size] == i)[0]).reshape(2, -1)
                   for i in range(4)]
        epochs = 1 if paired else 3
        schedule = np.concatenate([np.stack([rng.permuted(part, axis=1) for part in classes],
                                            axis=2).transpose(1, 0, 2) for _ in range(epochs)])
    if oracle.schema == UP_DOWN_SCHEMA:
        # Draw after the original schedule so its rows and down factors stay fixed.
        scale = 1024**-0.5
        initial += (rng.uniform(-scale, scale, (2, 1024)).astype(np.float32).astype(np.float64),
                    np.zeros((3072, 2)))
    rates = (0.01,) if paired else (0.001, 0.003, 0.01, 0.03)
    epsilon = 1e-8
    if oracle.schema == BLOCK_SCHEMA:
        initial += (rng.uniform(-scale, scale, (2, 3072)).astype(np.float32).astype(np.float64),
                    np.zeros((1024, 2)))
        rates = (0.001, 0.003, 0.01)
        # Bound sensitivity to rounding of near-zero cross-block gradients.
        epsilon = BLOCK_ADAM_EPSILON
    valid = slice(size, None)
    y = oracle.y[valid]
    base = oracle.base[valid]
    summary = dict(seed=294, base_ce=losses(base, y).mean(), base_accuracy=accuracy(base, y),
                   max_split_error=oracle.split_error, trials=[])
    if oracle.schema == BLOCK_SCHEMA:
        summary["adam_epsilon"] = epsilon
        if global_batch != 8:
            summary["global_batch"] = global_batch
    if oracle.schema != DOWN_SCHEMA:
        zero_logits, zero_gradients = oracle.compute(schedule[0].ravel(), *initial)
        if oracle.schema == UP_DOWN_SCHEMA:
            summary["max_down_error"] = oracle.down_error
        summary["max_zero_error"] = checked_error(zero_logits, oracle.base[schedule[0].ravel()])
        if [np.any(g) for g in zero_gradients] != [False, True, False, True]:
            raise ValueError("only the two B factors should receive gradients at initialization")
    best = None
    for rate in rates:
        weights = [p.copy() for p in initial]
        m, v = [0.] * len(weights), [0.] * len(weights)
        for step, batch in enumerate(schedule.reshape(-1, global_batch), 1):
            if step == 2:
                # Keep the nonzero second-step check for the selected learning rate.
                second_step = [p.copy() for p in weights]
            _, gradients = oracle.compute(batch, *weights)
            adamw_step(weights, gradients, m, v, step, rate, epsilon)
            if step % (size // global_batch):
                continue
            logits, _ = oracle.compute(valid, *weights)
            trial = dict(rate=rate, steps=step, ce=losses(logits, y).mean(),
                         accuracy=accuracy(logits, y))
            summary["trials"].append(trial)
            if best is None or trial["ce"] < best[0]["ce"]:
                best = (trial, [w.copy() for w in weights], second_step)
    trial, selected, second_step = best
    summary["gradient_errors"] = oracle.check_gradient(schedule[1].ravel(), second_step)
    summary["selected"] = trial
    if trial["ce"] >= summary["base_ce"] or trial["accuracy"] <= summary["base_accuracy"]:
        raise ValueError(f"no validation improvement: {summary}")
    return summary, initial, selected, schedule[:trial["steps"]]


def prepare(args):
    root = args.data_dir
    root.mkdir(mode=0o700)
    inputs = corpus()
    if args.paired:
        inputs["train"].extend(pair_splits()[TRAIN_PAIRS])
    development = inputs["train"] + inputs["validation"]
    rows = forward(args, development, features=True)

    def reference(examples, features):
        if args.two_blocks:
            return BlockReference(args.asset_root, examples, features)
        return Reference(args.asset_root, examples, features, args.up_down)

    oracle = reference(development, rows)
    summary, initial, selected, schedule = select(oracle, len(inputs["train"]), args.paired,
                                                  args.global_batch)
    summary.update(corpus_sha256=file_digest(CORPUS), prompt=PROMPT)
    if args.paired:
        summary["training_pairs_sha256"] = file_digest(TRAIN_PAIRS)
        summary["pair_schedule"] = args.paired
    save(root / "selection.json", summary)
    print(json.dumps(summary, ensure_ascii=False), flush=True)

    test = inputs["test"]
    holdout = forward(args, test, features=True)
    independent = reference(test, holdout)
    adapted, _ = independent.compute(slice(None), *selected)
    write_graphs(args.asset_root, root, args.up_down, args.two_blocks, args.trim_padding)
    trial = summary["selected"]
    recipe = dict(schema=oracle.schema,
                  base_sha256=MODEL["files"]["sourceModel"]["sha256"],
                  train_sha256=file_digest(root / "train.onnx"),
                  predict_sha256=file_digest(root / "predict.onnx"),
                  steps=trial["steps"], learning_rate=trial["rate"],
                  initial=factors(oracle.schema, initial),
                  shards=[[dict(x=rows[i]["x"], label=int(oracle.y[i])) for i in role.ravel()]
                          for role in schedule.transpose(1, 0, 2)],
                  holdout=[dict(x=r["x"], label=int(y)) for r, y in zip(holdout, independent.y)],
                  reference=dict(**factors(oracle.schema, selected), base=independent.base.tolist(),
                                 adapted=adapted.tolist()))
    if args.two_blocks:
        recipe["adam_epsilon"] = summary["adam_epsilon"]
        if args.global_batch != 8:
            recipe["global_batch"] = args.global_batch
    save(root / "recipe.json", recipe)
    print("recipe_sha256", file_digest(root / "recipe.json"))


def local_updates(oracle, initial, batches, rate, optimizer="sgd"):
    """The moments and bias correction counter belong to just this slice."""
    weights = [p.copy() for p in initial]
    m, v = [0.] * len(weights), [0.] * len(weights)
    for step, batch in enumerate(batches, 1):
        _, gradients = oracle.compute(batch, *weights)
        if optimizer == "local-adamw":
            adamw_step(weights, gradients, m, v, step, rate, BLOCK_ADAM_EPSILON)
        elif optimizer == "sgd":
            for weight, gradient in zip(weights, gradients):
                weight -= rate * gradient
        else:
            raise ValueError("unsupported local optimizer")
    if not all(np.isfinite(w).all() for w in weights):
        raise ValueError("non-finite local parameters")
    return weights


def interval_settings(mode, local_steps, partition="balanced", lookahead_roles=None,
                      optimizer="sgd"):
    if (type(local_steps) is not int or local_steps not in LOCAL_STEPS or
            mode not in ("fedavg", "sync-dp") or (mode == "sync-dp" and local_steps != 1) or
            optimizer not in ("sgd", "local-adamw")):
        raise ValueError("invalid Qwen optimizer or synchronization interval")
    settings = dict(optimizer=optimizer, mode=mode, local_steps=local_steps,
                    rounds=32 // local_steps if mode == "fedavg" else 0)
    if optimizer == "local-adamw":
        if mode != "fedavg" or partition != "balanced" or lookahead_roles is not None:
            raise ValueError("local AdamW requires balanced synchronous FedAvg")
        settings["adam_epsilon"] = BLOCK_ADAM_EPSILON
    if lookahead_roles is not None:
        if (settings["rounds"] < 2 or not isinstance(lookahead_roles, list) or not lookahead_roles or
                any(type(i) is not int or not 1 <= i < 4 for i in lookahead_roles) or
                lookahead_roles != sorted(set(lookahead_roles))):
            raise ValueError("lookahead requires ordered FedAvg members in 1..3 and multiple rounds")
        settings["lookahead_roles"] = lookahead_roles
    if partition != "balanced":
        if partition not in PARTITIONS or local_steps != 32:
            raise ValueError("Qwen partition changes require one 32-step FedAvg round")
        settings.update(partition=partition,
                        role_batch_rows=[1, 2, 2, 3] if partition == "unequal" else [2] * 4)
    return settings


def require_interval(record, **fields):
    for key, value in fields.items():
        if type(record.get(key)) is not type(value) or record[key] != value:
            raise ValueError(f"unexpected training schedule field {key}")
    if ("optimizer_digest" in record or "global_batch" in record or
            ("adam_epsilon" in record and record.get("optimizer") != "local-adamw")):
        raise ValueError("unexpected optimizer state or batch override")
    if "optimizer" in fields and (
            any((key in fields) != (key in record)
                for key in ("partition", "role_batch_rows", "lookahead_roles")) or
            any(type(i) is not int for i in record.get("lookahead_roles", [])) or
            any(type(width) is not int for width in record.get("role_batch_rows", []))):
        raise ValueError("unexpected Qwen interval partition")


def partition_rows(balanced, partition):
    """Reassign rows within each eight-row group, keeping original/paired counts equal."""
    if partition == "balanced":
        return balanced
    rng = np.random.default_rng(PARTITION_SEED)
    if partition == "unequal":
        # Move one row from role 0 to 3. Role 0 alternates AB and CD every
        # two steps. Keep opposite labels on the two visits to each pair.
        result = balanced.copy()
        for block in result.reshape(4, 4, 2, 8):
            first = rng.integers(2, size=2)
            for rows, keep in zip(block, np.r_[first, 1 - first]):
                rows[:] = rows[:, [keep, 2, 3, 4, 5, 6, 7, 1 - keep]]
        return result

    # Each source consists of ABCD. Swap sources together for two successive
    # steps, then keep AB/CD pairs (mild) or group the two copies of each class.
    groups = np.arange(balanced.size).reshape(32, 8)
    swap = np.repeat(rng.integers(2, size=16).astype(bool), 2)
    groups[swap] = np.roll(groups[swap], 4, axis=1)
    if partition == "severe":
        groups = groups[:, [0, 4, 1, 5, 2, 6, 3, 7]]
    return groups


def aggregate_deltas(current, bases, local, samples):
    """Apply deltas to the current version, subtracting each member's actual base."""
    return [parameter + sum(n * (w[j] - base[j]) for n, w, base in zip(samples, local, bases))
            / sum(samples) for j, parameter in enumerate(current)]


def compare_aggregation(initial, local, samples, weights, validation, validate):
    """Compare the FP64 factor average with an offline average of the unscaled BA matrices."""
    fractions = [n / sum(samples) for n in samples]
    equal = aggregate_deltas(initial, [initial] * len(local), local, [1] * len(samples))
    equal_metrics = validate(equal)
    gaps = {}
    product = []
    for layer, i in ((TARGET, 0), (PREV_TARGET, 2)):
        a, b = weights[i:i+2]
        # Concatenating rank-two factors represents sum(p_i B_i A_i) exactly.
        # Keep the original alpha/r multiplier in the validation forward pass.
        stacked_a = np.vstack([w[i] for w in local])
        stacked_b = np.hstack([p * w[i+1] for p, w in zip(fractions, local)])
        product.extend((stacked_a, stacked_b))
        factor_sq = product_sq = gap_sq = maximum = 0.0
        for start in range(0, len(b), 64):
            block = b[start:start+64] @ a
            target = stacked_b[start:start+64] @ stacked_a
            diff = block - target
            factor_sq += float(np.sum(block**2))
            product_sq += float(np.sum(target**2))
            gap_sq += float(np.sum(diff**2))
            maximum = max(maximum, float(np.max(np.abs(diff))))
        gaps[layer] = dict(factor_fro=factor_sq**0.5, product_fro=product_sq**0.5,
                           difference_fro=gap_sq**0.5, max_abs=maximum,
                           relative_fro=(gap_sq / product_sq)**0.5 if product_sq else None)
    product_metrics = validate(product)
    return dict(samples=samples, weights=fractions, factor_vs_product=gaps,
                equal_max_factor_error={name: float(np.max(np.abs(a - b)))
                                        for name, a, b in zip(LAYOUTS[BLOCK_SCHEMA], weights, equal)},
                equal_validation=equal_metrics, product_validation=product_metrics,
                equal_minus_weighted_ce=equal_metrics["ce"] - validation["ce"],
                product_minus_factor_ce=product_metrics["ce"] - validation["ce"])


def selected_trial(trials, local_adamw=False):
    if (tuple(t["rate"] for t in trials) != INTERVAL_RATES or
            any(t["steps"] != 32 or not np.isfinite(t["ce"]) for t in trials)):
        raise ValueError("unexpected validation trials")
    best = min(trials, key=lambda t: (t["ce"], -t["correct"]) if local_adamw else t["ce"])
    if not local_adamw and best["rate"] != SGD_RATE:
        raise ValueError("validation selection differs from the frozen SGD learning rate")
    return best


def federate(args):
    """Reuse the grouped eight-row inputs and trimmed graphs for one local epoch."""
    source = args.source_dir
    if args.data_dir.exists():
        raise FileExistsError(args.data_dir)
    interval = args.local_steps or (1 if args.sync_sgd else 32)
    settings = interval_settings("sync-dp" if args.sync_sgd else "fedavg", interval, args.partition,
                                 args.lookahead_roles, "local-adamw" if args.local_adamw else "sgd")
    recipe = read_json(source / "recipe.json", 512 << 20)
    selected = read_json(source / "selection.json")
    if (recipe["schema"] != BLOCK_SCHEMA or recipe["steps"] != 32 or
            recipe["base_sha256"] != MODEL["files"]["sourceModel"]["sha256"] or
            selected["pair_schedule"] != "grouped" or selected["prompt"] != PROMPT or
            selected["corpus_sha256"] != file_digest(CORPUS) or
            selected["training_pairs_sha256"] != file_digest(TRAIN_PAIRS) or
            selected["selected"]["steps"] != 32 or
            selected["selected"]["rate"] != recipe["learning_rate"] or
            any(record.get("adam_epsilon") != BLOCK_ADAM_EPSILON or
                any(k in record for k in ("optimizer", "mode", "local_steps", "rounds",
                                           "global_batch", "optimizer_digest", "partition",
                                           "role_batch_rows", "lookahead_roles"))
                for record in (recipe, selected)) or
            [len(s) for s in recipe["shards"]] != [128, 128]):
        raise ValueError("federate requires a grouped two-block batch-8 source")
    cached = args.reference_dir
    for kind, name in (("train", "qwen3_lora_train_trimmed"), ("predict", "qwen3_lora_predict")):
        path = source / (kind + ".onnx")
        if (file_digest(path) != recipe[kind + "_sha256"] or
                (cached and file_digest(cached / path.name) != recipe[kind + "_sha256"]) or
                onnx.load(path, load_external_data=False).graph.name != name):
            raise ValueError(f"unexpected two-block {kind} graph")

    # Rotate intact two-row pairs between roles every two updates. The sources
    # alternate original and paired rows, giving each role 16 examples per class.
    rows = [row for step in range(32) for shard in recipe["shards"]
            for row in shard[4 * step:4 * step + 4]]
    if [r["label"] for r in rows] != list(range(4)) * 64:
        raise ValueError("expected two ABCD microbatches per source step")
    groups = np.arange(len(rows)).reshape(32, 4, 2)
    balanced = np.stack([np.roll(group, i // 2, axis=0)
                         for i, group in enumerate(groups)]).reshape(32, 8)
    schedule = partition_rows(balanced, args.partition)
    if not np.array_equal(np.sort(schedule, axis=1), groups.reshape(32, 8)):
        raise ValueError("partition changed a training group")
    widths = settings.get("role_batch_rows", [2] * 4)
    roles = np.split(schedule, np.cumsum(widths)[:-1], axis=1)
    initial = [np.asarray(recipe["initial"][name], dtype=np.float64).reshape(FACTORS[name][2])
               for name in LAYOUTS[BLOCK_SCHEMA]]
    splits = corpus()
    valid = splits["validation"]
    identity = dict(steps=32, prompt=PROMPT, pair_schedule="grouped", rate_selection="sync-sgd",
                    corpus_sha256=selected["corpus_sha256"],
                    training_pairs_sha256=selected["training_pairs_sha256"],
                    source_recipe_sha256=file_digest(source / "recipe.json"))
    if cached:
        # Only reuse validation features and rate selection. All training and
        # test rows, initial factors and graph identities come from the source.
        prior = read_json(cached / "selection.json")
        require_interval(prior, **interval_settings("fedavg", 32), **identity,
                    validation_sha256=file_digest(cached / "validation.json"),
                    selected=selected_trial(prior["trials"]))
        validation = read_json(cached / "validation.json", 64 << 20)
        if [r["id"] for r in validation] != [str(i) for i in range(len(valid))]:
            raise ValueError("cached validation examples are missing or reordered")
    else:
        validation = forward(args, valid, features=True)
    # Check the frozen split against the full-model validation logits even on reuse.
    oracle = BlockReference(args.asset_root, [("", r["label"]) for r in rows] + valid,
                            rows + validation, check_from=len(rows))
    counts = [np.bincount(oracle.y[role.ravel()], minlength=4).tolist() for role in roles]
    for width, hist in zip(widths, counts):
        classes = {"mild": 2, "severe": 1}.get(args.partition, 4)
        if sorted(hist) != [0] * (4 - classes) + [32 * width // classes] * classes:
            raise ValueError("unexpected local training label distribution")
    validation_index = slice(len(rows), None)
    labels = oracle.y[validation_index]
    base_ce = float(losses(oracle.base[validation_index], labels).mean())

    def validate(weights):
        logits, _ = oracle.compute(validation_index, *weights, forward_only=True)
        correct = int(np.count_nonzero(logits.argmax(axis=1) == labels))
        return dict(ce=float(losses(logits, labels).mean()), accuracy=correct / len(labels),
                    correct=correct)

    # The SGD controls share their original rate. Local AdamW selects its own below.
    if cached:
        if (prior["role_class_counts"] != [[16] * 4] * 4 or not np.allclose(
                [prior["base_ce"], prior["max_split_error"]], [base_ce, oracle.split_error],
                atol=1e-12, rtol=1e-9)):
            raise ValueError("cached validation baseline or training distribution differs")
        trials, best = prior["trials"], prior["selected"]
    elif not args.local_adamw:
        trials = [dict(rate=rate, steps=32, **validate(local_updates(oracle, initial, balanced, rate)))
                  for rate in INTERVAL_RATES]
        best = selected_trial(trials)

    def run(rate):
        local, samples = [], []
        weights = previous = initial
        ahead = settings.get("lookahead_roles", [])
        curve = []
        for begin in range(0, 32, interval):
            end = begin + interval
            if args.sync_sgd:
                weights = local_updates(oracle, weights, schedule[begin:end], rate)
            else:
                spans = [role[begin:end] for role in roles]
                bases = [previous if i in ahead else weights for i in range(len(spans))]
                local = [local_updates(oracle, base, role, rate, settings["optimizer"])
                         for base, role in zip(bases, spans)]
                samples = [role.size for role in spans]
                previous, weights = weights, aggregate_deltas(weights, bases, local, samples)
            metrics = validate(weights)
            # Identify the offline FP64 trajectory separately from the native FP32 table.
            digest = hashlib.sha256(b"".join(w.astype("<f8", copy=False).tobytes() for w in weights))
            curve.append(dict(version=end // interval, samples=end * 8,
                              factors_sha256=digest.hexdigest(), **metrics))
            if ahead:
                parent = begin // interval
                curve[-1]["base_versions"] = [parent - int(parent > 0 and i in ahead)
                                               for i in range(len(roles))]
        return weights, curve, local, samples, metrics

    if args.local_adamw:
        # Choose by validation loss at the final commit, before opening the test split.
        identity["rate_selection"] = "local-adamw"
        runs = {rate: run(rate) for rate in INTERVAL_RATES}
        trials = [dict(rate=rate, steps=32, **outcome[-1]) for rate, outcome in runs.items()]
        best = selected_trial(trials, local_adamw=True)
        weights, curve, local, samples, metrics = runs[best["rate"]]
    else:
        weights, curve, local, samples, metrics = run(best["rate"])
    summary = dict(**settings, **identity, role_class_counts=counts,
                   max_split_error=oracle.split_error, base_ce=base_ce,
                   trials=trials, selected=best, federated_validation=metrics,
                   validation_curve=curve)
    if cached:
        summary["reference_selection_sha256"] = file_digest(cached / "selection.json")
    if interval == 32:
        if args.partition != "balanced":
            summary["partition_seed"] = PARTITION_SEED
        summary["aggregation"] = compare_aggregation(initial, local, samples, weights,
                                                     metrics, validate)
    del oracle

    held = recipe["holdout"]
    if (len(recipe["reference"]["base"]) != len(held) or
            [r["label"] for r in held] != [label for _, label in splits["test"]]):
        raise ValueError("unexpected two-block holdout")
    independent = BlockReference(args.asset_root, splits["test"],
                                 [dict(row, logits=base) for row, base in
                                  zip(held, recipe["reference"]["base"])])
    adapted, _ = independent.compute(slice(None), *weights, forward_only=True)
    recipe.pop("adam_epsilon")
    recipe.update(**settings, learning_rate=best["rate"],
                  shards=[[rows[i] for i in shard.ravel()]
                          for shard in schedule.reshape(32, 2, 4).transpose(1, 0, 2)],
                  reference=dict(**factors(BLOCK_SCHEMA, weights), base=independent.base.tolist(),
                                 adapted=adapted.tolist()))
    root = args.data_dir
    root.mkdir(mode=0o700)
    for name in ("train.onnx", "predict.onnx"):
        shutil.copyfile(source / name, root / name)
    save(root / "validation.json", validation)
    summary["validation_sha256"] = file_digest(root / "validation.json")
    save(root / "selection.json", summary)
    save(root / "recipe.json", recipe)
    print(json.dumps(summary, ensure_ascii=False))
    print("recipe_sha256", file_digest(root / "recipe.json"))


def write_peft(directory, parameters):
    targets = list(dict.fromkeys(FACTORS[p["name"]][0] for p in parameters))
    config = dict(base_model_name_or_path="Qwen/Qwen3-0.6B", peft_type="LORA",
                  task_type="CAUSAL_LM", inference_mode=True, target_modules=targets,
                  r=2, lora_alpha=4, bias="none", lora_dropout=0.0)
    if PREV_TARGET in targets:
        config.update(target_modules=["down_proj"], layers_to_transform=[26, 27])
    header = {"__metadata__": {"format": "pt"}}
    payloads = []
    offset = 0
    for parameter in parameters:
        target, factor, _ = FACTORS[parameter["name"]]
        key = f"base_model.model.{target}.lora_{factor}.weight"
        data = np.asarray(parameter["values"], dtype="<f4").tobytes()
        header[key] = dict(dtype="F32", shape=parameter["shape"],
                           data_offsets=[offset, offset + len(data)])
        payloads.append(data)
        offset += len(data)
    save(directory / "adapter_config.json", config)
    # Reuse the host checkpoint writer without importing any model runtime.
    writer = import_module("prepare-wan-int8-checkpoint").write_safetensors
    writer(str(directory / "adapter_model.safetensors"), header, payloads)


def score(rows, y):
    logits = np.asarray([r["logits"] for r in rows])
    full_nll = np.asarray([r["logsumexp"] for r in rows]) - logits[np.arange(len(y)), y]
    top = np.asarray([r["top_id"] for r in rows])
    predicted = logits.argmax(axis=1)
    confusion = np.zeros((4, 4), dtype=np.int64)
    np.add.at(confusion, (y, predicted), 1)
    metrics = dict(count=len(y), correct=int(sum(predicted == y)), accuracy=accuracy(logits, y),
                   ce=float(losses(logits, y).mean()), confusion=confusion.tolist(),
                   unrestricted_correct=int(sum(top == y + 32)), unrestricted_nll=float(full_nll.mean()))
    return metrics, logits


def evaluate(args, directory, recipe):
    tables = corpus()["test"]
    y = np.asarray([label for _, label in tables])
    if [r["label"] for r in recipe["holdout"]] != y.tolist():
        raise ValueError("test labels differ from the prepared examples")
    probe = read_json(args.probe_root / "result/logits.json")
    metrics = {}
    for mode, adapter in (("base", None), ("adapted", directory)):
        rows = forward(args, tables, adapter=adapter)
        metrics[mode], logits = score(rows, y)
        metrics[mode].update(
            max_probe_error=checked_error(logits, probe[mode], 1e-4, 1e-5),
            max_reference_error=checked_error(logits, recipe["reference"][mode]))
        if not np.array_equal(logits.argmax(axis=1), np.argmax(probe[mode], axis=1)):
            raise ValueError("full Qwen and installed tail choose different services")
    if recipe.get("optimizer") != "sgd" and (
            metrics["adapted"]["ce"] >= metrics["base"]["ce"] or
            metrics["adapted"]["correct"] <= metrics["base"]["correct"]):
        raise ValueError(f"routing did not improve: {metrics}")
    return metrics


def export(args):
    manifest = read_json(args.probe_root / "probe-manifest.json")
    root = args.data_dir
    schema = manifest.get("recipe_schema", DOWN_SCHEMA)
    recipe = read_json(root / "recipe.json", (512 if schema == BLOCK_SCHEMA else 64) << 20)
    selected = read_json(root / "selection.json")
    if schema not in LAYOUTS or recipe["schema"] != schema:
        raise ValueError("unsupported Qwen LoRA recipe")
    batch = recipe.get("global_batch", 8)
    if (batch not in ((8, 16) if schema == BLOCK_SCHEMA else (8,)) or
            any(type(r.get("global_batch", 8)) is not int or r.get("global_batch", 8) != batch
                for r in (selected, recipe, manifest)) or len(recipe["shards"]) * 4 != batch):
        raise ValueError("Qwen global batch mismatch")
    has_interval = any(key in record for record in (selected, recipe)
                       for key in ("optimizer", "mode", "local_steps", "rounds", "partition",
                                   "role_batch_rows", "lookahead_roles"))
    versions = recipe["steps"]
    if has_interval:
        settings = interval_settings(recipe["mode"], recipe["local_steps"],
                                     recipe.get("partition", "balanced"), recipe.get("lookahead_roles"),
                                     recipe["optimizer"])
        rounds = settings["rounds"]
        versions = rounds or 32
        for record in (selected, recipe):
            require_interval(record, **settings, steps=32)
        adaptive = recipe["optimizer"] == "local-adamw"
        require_interval(selected, rate_selection="local-adamw" if adaptive else "sync-sgd",
                         selected=selected_trial(selected["trials"], adaptive))
        require_interval(manifest, replicas=4, layout_steps=0 if rounds else 32, layout_rounds=rounds,
                    **{key: value for key, value in settings.items() if key != "rounds"})
        # The original K=32 manifest used whole shards without an explicit table.
        whole = (not adaptive and rounds == 1 and "partition" not in settings and
                 all(role["step_ranges"] == [] for role in manifest["roles"]))
        for i, rows in enumerate(settings.get("role_batch_rows", [2] * 4)):
            role = manifest["roles"][i]
            width = rows * settings["local_steps"]
            ranges = [dict(begin=j * width, count=width) for j in range(versions)]
            if (role["role_index"] != i or role["shard"]["rows"] != rows * 32 or
                    (not whole and role["step_ranges"] != ranges)):
                raise ValueError("Qwen interval shard or range mismatch")
        if (schema != BLOCK_SCHEMA or [len(s) for s in recipe["shards"]] != [128, 128] or
                (adaptive and manifest.get("hierarchical", False)) or
                manifest["geometry"]["batch_rows"] != 2 or
                manifest["geometry"]["sample_capacity"] != 4 or
                selected["validation_sha256"] != file_digest(root / "validation.json") or
                "training_pairs_sha256" not in selected):
            raise ValueError("Qwen interval layout or source mismatch")
    elif (manifest.get("mode", "sync-dp") != "sync-dp" or
          any(k in manifest for k in ("optimizer", "local_steps", "partition", "role_batch_rows",
                                      "lookahead_roles")) or
          manifest["layout_steps"] != recipe["steps"]):
        raise ValueError("Qwen training mode mismatch")
    elif schema == BLOCK_SCHEMA and any(record.get("adam_epsilon") != BLOCK_ADAM_EPSILON
                                        for record in (selected, recipe, manifest)):
        raise ValueError("Qwen two-block AdamW epsilon mismatch")
    if schema != DOWN_SCHEMA and selected.get("pair_schedule") != "grouped":
        raise ValueError("two-layer recipe requires grouped training pairs")
    if ("training_pairs_sha256" in selected and
            selected["training_pairs_sha256"] != file_digest(TRAIN_PAIRS)):
        raise ValueError("paired training requests differ from preparation")
    if (manifest["dataset"] != "qwen" or selected["prompt"] != PROMPT or
            selected["corpus_sha256"] != file_digest(CORPUS) or
            selected["selected"]["steps"] != recipe["steps"] or
            selected["selected"]["rate"] != recipe["learning_rate"] or
            manifest["learning_rate"] != recipe["learning_rate"] or
            manifest["recipe_digest"] != "sha256:" + file_digest(root / "recipe.json") or
            manifest["base_sha256"] != MODEL["files"]["sourceModel"]["sha256"] or
            manifest["training_source_digest"] != "sha256:" + recipe["train_sha256"] or
            manifest["prediction_source_digest"] != "sha256:" + recipe["predict_sha256"]):
        raise ValueError("corpus, model or training graph identity mismatch")
    directory = args.probe_root / "result"
    path = directory / "training-result.bin"
    digest = (directory / "expected-digest.txt").read_text().strip()
    if digest != "sha256:" + file_digest(path):
        raise ValueError("result differs from the installed training receipt")
    result = read_json(path)
    bindings = ("program_digest", "layout_digest", "initializer_digest", "frozen_base_digest")
    members = manifest["replicas"]
    ports = json.loads(manifest["program_canonical_json"])["layout"]["parameters"]
    count = len(LAYOUTS[schema])
    if (type(members) is not int or members not in (1, 2, 4) or len(manifest["roles"]) != members or
            result["schema"] != "ndnsf-di-training-result-v1" or result["member_count"] != members or
            type(result["final_version"]) is not int or
            result["final_version"] != versions or
            ("optimizer_digest" in result if has_interval else not result.get("optimizer_digest")) or
            any(manifest[key] != result[key] for key in bindings) or
            len(result["parameters"]) != count or len(ports) != count):
        raise ValueError("unexpected training result binding")
    errors = {}
    frozen = {TARGET: "Wq", UP_TARGET: "upWq", PREV_TARGET: "prevWq"}
    for parameter, port, name in zip(result["parameters"], ports, LAYOUTS[schema]):
        target, factor, shape = FACTORS[name]
        if (parameter["name"] != name or parameter["shape"] != shape or
                port["name"] != name or port["shape"] != shape or port["lora_layer"] != target or
                port["lora_factor"] != factor or port["lora_rank"] != 2 or port["lora_alpha"] != 4 or
                port["frozen_layer"] != frozen[target] or
                parameter["dtype"] != "float32" or len(parameter["values"]) != np.prod(shape)):
            raise ValueError("unexpected trained parameter layout")
        errors[name] = checked_error(parameter["values"], recipe["reference"][name], 5e-5, 5e-4)
    if args.adapter.exists():
        raise FileExistsError(args.adapter)
    with tempfile.TemporaryDirectory(dir=args.adapter.parent) as temporary:
        stage = Path(temporary)
        native = stage / "native"
        native.mkdir()
        (native / "program.json").write_bytes(manifest["program_canonical_json"].encode("utf-8"))
        (native / "training-result.bin").write_bytes(path.read_bytes())
        if ("sha256:" + file_digest(native / "program.json") != result["program_digest"] or
                "sha256:" + file_digest(native / "training-result.bin") != digest):
            raise ValueError("native reload files differ from the installed training receipt")
        (native / "expected-digest.txt").write_text(digest + "\n", encoding="ascii")
        write_peft(stage, result["parameters"])
        metrics = evaluate(args, stage, recipe)
        receipt = dict(result_digest=digest, parameter_digest=result["parameter_digest"],
                       member_count=members, steps=result["final_version"],
                       learning_rate=recipe["learning_rate"],
                       program_digest=result["program_digest"],
                       **(settings if has_interval else dict(optimizer_digest=result["optimizer_digest"])),
                       base_sha256=manifest["base_sha256"], recipe_digest=manifest["recipe_digest"],
                       weights_sha256=file_digest(stage / "adapter_model.safetensors"),
                       config_sha256=file_digest(stage / "adapter_config.json"),
                       max_factor_error=errors, test=metrics, prompt=PROMPT,
                       services=dict(zip(CODES, SERVICES)))
        save(stage / "routing.json", receipt)
        stage.rename(args.adapter)
    print(json.dumps(receipt, ensure_ascii=False))


def validate_adapter(directory):
    receipt = read_json(directory / "routing.json")
    if any(key in receipt for key in ("optimizer", "mode", "local_steps", "rounds", "partition",
                                      "role_batch_rows", "lookahead_roles")):
        settings = interval_settings(receipt["mode"], receipt["local_steps"],
                                     receipt.get("partition", "balanced"), receipt.get("lookahead_roles"),
                                     receipt["optimizer"])
        require_interval(receipt, **settings, member_count=4, steps=settings["rounds"] or 32)
        if receipt["optimizer"] == "local-adamw" and receipt.get("learning_rate") not in INTERVAL_RATES:
            raise ValueError("local AdamW rate is outside the validation sweep")
    if (receipt["base_sha256"] != MODEL["files"]["sourceModel"]["sha256"] or
            receipt["weights_sha256"] != file_digest(directory / "adapter_model.safetensors") or
            receipt["config_sha256"] != file_digest(directory / "adapter_config.json") or
            receipt["prompt"] != PROMPT or receipt["services"] != dict(zip(CODES, SERVICES))):
        raise ValueError("adapter differs from the verified routing export")
    return receipt


def benchmark(args):
    receipt = validate_adapter(args.adapter)
    if args.output.exists():
        raise FileExistsError(args.output)
    path = args.scenes
    examples = pair_splits()[path]
    models = [("base", None)]
    baselines = {}
    for i, directory in enumerate(args.baseline_adapter, 1):
        key = "previous" if i == 1 else f"previous{i}"
        baselines[key] = validate_adapter(directory)["weights_sha256"]
        models.append((key, directory))
    models.append(("lora", args.adapter))
    y = np.asarray([label for _, label in examples])
    prompts = {"private": PROMPT}
    if not args.private_only:
        prompts["mapped"] = MAPPED_PROMPT
    contrasts = [(f"{model}_{name}", f"lora_{name}")
                 for model, _ in models[:-1] for name in prompts]
    if "mapped" in prompts:
        contrasts.append(("base_mapped", "lora_private"))
    conditions = {}
    hits = {}
    for name, prompt in prompts.items():
        for model, adapter in models:
            key = f"{model}_{name}"
            before = resource.getrusage(resource.RUSAGE_CHILDREN)
            start = time.perf_counter()
            rows = forward(args, examples, adapter=adapter, prompt=prompt)
            wall = time.perf_counter() - start
            after = resource.getrusage(resource.RUSAGE_CHILDREN)
            metrics, logits = score(rows, y)
            predicted = logits.argmax(axis=1)
            hits[key] = predicted == y
            pairs = hits[key].reshape(-1, 2).all(axis=1)
            metrics.update(predictions="".join(CODES[i] for i in predicted),
                           top_ids=[r["top_id"] for r in rows],
                           pairs_both_correct=int(pairs.sum()),
                           wall_seconds=wall, user_seconds=after.ru_utime - before.ru_utime,
                           system_seconds=after.ru_stime - before.ru_stime)
            conditions[key] = metrics
            print(key, metrics["correct"], "of", len(y), flush=True)
    comparisons = []
    for first, second in contrasts:
        a, b = hits[first], hits[second]
        comparisons.append(dict(first=first, second=second, both_correct=int(sum(a & b)),
                                first_only=int(sum(a & ~b)), second_only=int(sum(~a & b)),
                                both_wrong=int(sum(~a & ~b))))
    save(args.output, dict(pairs_sha256=file_digest(path), corpus_sha256=file_digest(CORPUS),
                           previous_weights_sha256=baselines.get("previous"),
                           baseline_weights=baselines,
                           base_sha256=receipt["base_sha256"],
                           result_digest=receipt["result_digest"],
                           weights_sha256=receipt["weights_sha256"],
                           prompts=prompts, conditions=conditions, comparisons=comparisons))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--asset-root", type=Path, required=True)
    parser.add_argument("--forward", type=Path, required=True)
    modes = parser.add_subparsers(dest="mode", required=True)
    prepare_cli = modes.add_parser("prepare")
    prepare_cli.add_argument("--data-dir", type=Path, required=True)
    projections = prepare_cli.add_mutually_exclusive_group()
    projections.add_argument("--up-down", action="store_true",
                             help="train both MLP projections with --group-pairs")
    projections.add_argument("--two-blocks", action="store_true",
                             help="train down projections in blocks 26 and 27 with --group-pairs")
    schedules = prepare_cli.add_mutually_exclusive_group()
    schedules.add_argument("--paired", action="store_const", const="independent",
                           help="shuffle 128 original and 128 paired requests by class")
    schedules.add_argument("--group-pairs", dest="paired", action="store_const", const="grouped",
                           help="keep each scene in one microbatch")
    prepare_cli.add_argument("--global-batch", type=int, choices=(8, 16), default=8,
                             help="rows per update (default 8, 16 requires --two-blocks)")
    prepare_cli.add_argument("--trim-padding", action="store_true",
                             help="skip trailing masked batch rows in two-block training")
    federate_cli = modes.add_parser("federate")
    federate_cli.add_argument("--source-dir", type=Path, required=True,
                              help="grouped two-block batch-8 directory with trimmed training graph")
    federate_cli.add_argument("--data-dir", type=Path, required=True)
    federate_cli.add_argument("--reference-dir", type=Path,
                              help="reuse validation rows and selected rate from the K=32 reference")
    federate_cli.add_argument("--local-steps", type=int, choices=LOCAL_STEPS,
                              help="local updates per FedAvg round (default 32)")
    federate_cli.add_argument("--lookahead-roles", nargs="+", type=int, choices=(1, 2, 3),
                              help="ordered members computing the next interval one version early")
    federate_cli.add_argument("--partition", choices=PARTITIONS, default="balanced",
                              help="role label or sample distribution (changes require K=32)")
    federate_cli.add_argument("--local-adamw", action="store_true",
                              help="use fresh local AdamW moments in each FedAvg round")
    federate_cli.add_argument("--sync-sgd", action="store_true",
                              help="use synchronous eight-row SGD (local interval 1)")
    federate_cli.set_defaults(two_blocks=True, up_down=False)
    export_cli = modes.add_parser("export")
    export_cli.add_argument("--data-dir", type=Path, required=True)
    export_cli.add_argument("--probe-root", type=Path, required=True)
    export_cli.add_argument("--adapter", type=Path, required=True)
    bench = modes.add_parser("benchmark")
    bench.add_argument("--adapter", type=Path, required=True)
    bench.add_argument("--baseline-adapter", type=Path, action="append", default=[],
                       help="compare an earlier export, repeat for additional baselines")
    scenes = bench.add_mutually_exclusive_group()
    bench.set_defaults(scenes=PAIRS)
    scenes.add_argument("--fresh", dest="scenes", action="store_const", const=TEST_PAIRS,
                        help="use independent T010 scenes")
    scenes.add_argument("--audit", dest="scenes", action="store_const", const=AUDIT_PAIRS,
                        help="use independent T011 scenes")
    bench.add_argument("--private-only", action="store_true", help="score only the training prompt")
    bench.add_argument("--output", type=Path, required=True)
    predict = modes.add_parser("predict")
    predict.add_argument("--adapter", type=Path, required=True)
    predict.add_argument("--text", required=True)
    args = parser.parse_args()
    if args.mode == "prepare" and args.up_down and args.paired != "grouped":
        parser.error("--up-down requires --group-pairs")
    if args.mode == "prepare" and args.two_blocks and args.paired != "grouped":
        parser.error("--two-blocks requires --group-pairs")
    if args.mode == "prepare" and args.global_batch == 16 and not args.two_blocks:
        parser.error("--global-batch 16 requires --two-blocks")
    if args.mode == "prepare" and args.trim_padding and not args.two_blocks:
        parser.error("--trim-padding requires --two-blocks")
    validate_manifest(args.asset_root / "asset-manifest.json", MODEL)
    if args.mode == "prepare":
        prepare(args)
    elif args.mode == "federate":
        federate(args)
    elif args.mode == "export":
        export(args)
    elif args.mode == "benchmark":
        benchmark(args)
    else:
        validate_adapter(args.adapter)
        row, = forward(args, [(args.text, None)], adapter=args.adapter)
        label = int(np.argmax(row["logits"]))
        print(json.dumps(dict(code=CODES[label], service=SERVICES[label], **row),
                         ensure_ascii=False))


if __name__ == "__main__":
    main()
