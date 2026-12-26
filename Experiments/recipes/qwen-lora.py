#!/usr/bin/env python3
"""Offline Qwen3 routing corpus, numerical oracle and deployment export for Spec 294."""
from __future__ import annotations

import argparse
from importlib import import_module
import json
from pathlib import Path
import resource
import subprocess
import sys
import tempfile
import time
import unicodedata

import numpy as np

from qwen_lora_graph import load_frozen, write_graphs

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
DOWN_SCHEMA = "qwen-down-lora-v1"
UP_DOWN_SCHEMA = "qwen-up-down-lora-v1"
FACTORS = {
    "A": (TARGET, "A", [2, 3072]),
    "B": (TARGET, "B", [1024, 2]),
    "upA": (UP_TARGET, "A", [2, 1024]),
    "upB": (UP_TARGET, "B", [3072, 2]),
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
        if adapter:
            command.extend(["--adapter", adapter])
        subprocess.run(command, check=True, timeout=900)
        result = read_json(outputs, 64 << 20)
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
        self.up_down = up_down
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
        if self.up_down:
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
        if self.up_down:
            du = dz @ (self.weight if omit_adapter_gradient else weight)
            d_up = self.gate[index] * du
            gradients += (2 * (d_up @ up_b).T @ x, 2 * d_up.T @ up_low)
        return logits, gradients

    def check_gradient(self, batch, parameters):
        _, gradients = self.compute(batch, *parameters)
        errors = {}
        if self.up_down:
            _, incomplete = self.compute(batch, *parameters, omit_adapter_gradient=True)
        for i, (name, matrix, grad) in enumerate(zip(FACTORS, parameters, gradients)):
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
            if name.startswith("up"):
                gap = abs(incomplete[i][index] - numeric)
                if gap <= 1e-7 + 1e-5 * abs(numeric):
                    raise ValueError("finite difference did not detect missing down LoRA gradient")
                errors[name + "_omitted_down_gap"] = gap
        return errors


def factors(parameters):
    return {name: value.ravel().tolist() for name, value in zip(FACTORS, parameters)}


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


def select(oracle, size, paired):
    """Use the original validation sweep or replay its fixed update budget on paired data."""
    rng = np.random.default_rng(294)
    scale = 3072**-0.5
    initial = (rng.uniform(-scale, scale, (2, 3072)).astype(np.float32).astype(np.float64),
               np.zeros((1024, 2)))
    if paired == "grouped":
        schedule = grouped_schedule(rng, oracle.y[:size])
    else:
        # Split each class once between Providers. Shuffle within each shard per epoch.
        classes = [rng.permutation(np.where(oracle.y[:size] == i)[0]).reshape(2, -1)
                   for i in range(4)]
        epochs = 1 if paired else 3
        schedule = np.concatenate([np.stack([rng.permuted(part, axis=1) for part in classes],
                                            axis=2).transpose(1, 0, 2) for _ in range(epochs)])
    if oracle.up_down:
        # Draw after the original schedule so its rows and down factors stay fixed.
        scale = 1024**-0.5
        initial += (rng.uniform(-scale, scale, (2, 1024)).astype(np.float32).astype(np.float64),
                    np.zeros((3072, 2)))
    rates = (0.01,) if paired else (0.001, 0.003, 0.01, 0.03)
    valid = slice(size, None)
    y = oracle.y[valid]
    base = oracle.base[valid]
    summary = dict(seed=294, base_ce=losses(base, y).mean(), base_accuracy=accuracy(base, y),
                   max_split_error=oracle.split_error, trials=[])
    if oracle.up_down:
        zero_logits, zero_gradients = oracle.compute(schedule[0].ravel(), *initial)
        summary["max_down_error"] = oracle.down_error
        summary["max_zero_error"] = checked_error(zero_logits, oracle.base[schedule[0].ravel()])
        if [np.any(g) for g in zero_gradients] != [False, True, False, True]:
            raise ValueError("only the two B factors should receive gradients at initialization")
    best = None
    for rate in rates:
        weights = [p.copy() for p in initial]
        m, v = [0.] * len(weights), [0.] * len(weights)
        for step, batch in enumerate(schedule.reshape(-1, 8), 1):
            if step == 2 and rate == rates[0]:
                summary["gradient_errors"] = oracle.check_gradient(batch, weights)
            _, gradients = oracle.compute(batch, *weights)
            for i, g in enumerate(gradients):
                m[i] = 0.9 * m[i] + 0.1 * g
                v[i] = 0.999 * v[i] + 0.001 * g**2
                update = m[i] / (1 - 0.9**step) / (np.sqrt(v[i] / (1 - 0.999**step)) + 1e-8)
                weights[i] -= rate * update
            if step % (size // 8):
                continue
            logits, _ = oracle.compute(valid, *weights)
            trial = dict(rate=rate, steps=step, ce=losses(logits, y).mean(),
                         accuracy=accuracy(logits, y))
            summary["trials"].append(trial)
            if best is None or trial["ce"] < best[0]["ce"]:
                best = (trial, [w.copy() for w in weights])
    trial, selected = best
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
    oracle = Reference(args.asset_root, development, rows, args.up_down)
    summary, initial, selected, schedule = select(oracle, len(inputs["train"]), args.paired)
    summary.update(corpus_sha256=file_digest(CORPUS), prompt=PROMPT)
    if args.paired:
        summary["training_pairs_sha256"] = file_digest(TRAIN_PAIRS)
        summary["pair_schedule"] = args.paired
    save(root / "selection.json", summary)
    print(json.dumps(summary, ensure_ascii=False), flush=True)

    test = inputs["test"]
    holdout = forward(args, test, features=True)
    independent = Reference(args.asset_root, test, holdout, args.up_down)
    adapted, _ = independent.compute(slice(None), *selected)
    write_graphs(args.asset_root, root, args.up_down)
    trial = summary["selected"]
    recipe = dict(schema=UP_DOWN_SCHEMA if args.up_down else DOWN_SCHEMA,
                  base_sha256=MODEL["files"]["sourceModel"]["sha256"],
                  train_sha256=file_digest(root / "train.onnx"),
                  predict_sha256=file_digest(root / "predict.onnx"),
                  steps=trial["steps"], learning_rate=trial["rate"], initial=factors(initial),
                  shards=[[dict(x=rows[i]["x"], label=int(oracle.y[i])) for i in role.ravel()]
                          for role in schedule.transpose(1, 0, 2)],
                  holdout=[dict(x=r["x"], label=int(y)) for r, y in zip(holdout, independent.y)],
                  reference=dict(**factors(selected), base=independent.base.tolist(),
                                 adapted=adapted.tolist()))
    save(root / "recipe.json", recipe)
    print("recipe_sha256", file_digest(root / "recipe.json"))


def write_peft(directory, parameters):
    targets = [TARGET, UP_TARGET] if len(parameters) == 4 else [TARGET]
    config = dict(base_model_name_or_path="Qwen/Qwen3-0.6B", peft_type="LORA",
                  task_type="CAUSAL_LM", inference_mode=True, target_modules=targets,
                  r=2, lora_alpha=4, bias="none", lora_dropout=0.0)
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
    if (metrics["adapted"]["ce"] >= metrics["base"]["ce"] or
            metrics["adapted"]["correct"] <= metrics["base"]["correct"]):
        raise ValueError(f"routing did not improve: {metrics}")
    return metrics


def export(args):
    manifest = read_json(args.probe_root / "probe-manifest.json")
    root = args.data_dir
    recipe = read_json(root / "recipe.json", 64 << 20)
    selected = read_json(root / "selection.json")
    if recipe["schema"] not in (DOWN_SCHEMA, UP_DOWN_SCHEMA):
        raise ValueError("unsupported Qwen LoRA recipe")
    up_down = recipe["schema"] == UP_DOWN_SCHEMA
    if up_down and selected.get("pair_schedule") != "grouped":
        raise ValueError("two-layer recipe requires grouped training pairs")
    if ("training_pairs_sha256" in selected and
            selected["training_pairs_sha256"] != file_digest(TRAIN_PAIRS)):
        raise ValueError("paired training requests differ from preparation")
    if (manifest["dataset"] != "qwen" or selected["prompt"] != PROMPT or
            selected["corpus_sha256"] != file_digest(CORPUS) or
            selected["selected"]["steps"] != recipe["steps"] or
            selected["selected"]["rate"] != recipe["learning_rate"] or
            manifest["layout_steps"] != recipe["steps"] or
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
    count = 4 if up_down else 2
    if (type(members) is not int or members not in (1, 2, 4) or len(manifest["roles"]) != members or
            result["schema"] != "ndnsf-di-training-result-v1" or result["member_count"] != members or
            result["final_version"] != recipe["steps"] or not result["optimizer_digest"] or
            any(manifest[key] != result[key] for key in bindings) or
            len(result["parameters"]) != count or len(ports) != count):
        raise ValueError("unexpected training result binding")
    errors = {}
    for parameter, port, name in zip(result["parameters"], ports, FACTORS):
        target, factor, shape = FACTORS[name]
        if (parameter["name"] != name or parameter["shape"] != shape or
                port["name"] != name or port["shape"] != shape or port["lora_layer"] != target or
                port["lora_factor"] != factor or port["lora_rank"] != 2 or port["lora_alpha"] != 4 or
                port["frozen_layer"] != ("Wq" if target == TARGET else "upWq") or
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
                       program_digest=result["program_digest"],
                       optimizer_digest=result["optimizer_digest"],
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
    prepare_cli.add_argument("--up-down", action="store_true",
                             help="train both MLP projections with --group-pairs")
    schedules = prepare_cli.add_mutually_exclusive_group()
    schedules.add_argument("--paired", action="store_const", const="independent",
                           help="shuffle 128 original and 128 paired requests by class")
    schedules.add_argument("--group-pairs", dest="paired", action="store_const", const="grouped",
                           help="keep each scene in one microbatch for the same 32 updates")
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
    validate_manifest(args.asset_root / "asset-manifest.json", MODEL)
    if args.mode == "prepare":
        prepare(args)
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
