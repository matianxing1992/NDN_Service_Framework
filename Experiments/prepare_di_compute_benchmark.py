"""Prepare one portable FP32 compute suite and NumPy FP64 oracle, off the runtime path."""

import argparse
import hashlib
import json
from pathlib import Path

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper

SEED = 295
CASES = ("dense-row", "dense-batch", "prefill", "decode", "denoise")


class Graph:
    def __init__(self, rng):
        self.rng = rng
        self.nodes = []
        self.weights = []

    def constant(self, value):
        name = f"w{len(self.weights)}"
        self.weights.append(numpy_helper.from_array(np.asarray(value), name))
        return name

    def op(self, kind, *args, **attrs):
        name = f"v{len(self.nodes)}"
        self.nodes.append(helper.make_node(kind, list(args), [name], name=name, **attrs))
        return name

    def linear(self, x, ref, width):
        dim = ref.shape[-1]
        weight = (self.rng.standard_normal((dim, width)) / np.sqrt(dim)).astype("f4")
        return self.op("MatMul", x, self.constant(weight)), ref @ weight

    def mlp(self, x, ref):
        width = ref.shape[-1]
        h, y = self.linear(x, ref, 4 * width)
        return self.linear(self.op("Relu", h), np.maximum(0, y), width)

    def attention(self, x, ref, *, decode=False, causal=False):
        length, width = ref.shape
        count, heads = (1 if decode else length), width // 64
        q = x
        if decode:
            q = self.op("Slice", x, self.constant([length - 1]), self.constant([length]))
        parts = []
        for name, data in ((q, ref[-count:]), (x, ref), (x, ref)):
            key, matrix = self.linear(name, data, width)
            shape = [len(data), heads, 64]
            key = self.op("Reshape", key, self.constant(shape))
            parts.append((self.op("Transpose", key, perm=[1, 0, 2]),
                          matrix.reshape(shape).transpose(1, 0, 2)))
        (q, qr), (k, kr), (v, vr) = parts
        logits = self.op("MatMul", q, self.op("Transpose", k, perm=[0, 2, 1]))
        logits = self.op("Mul", logits, self.constant(np.float32(0.125)))
        scores = (qr @ kr.transpose(0, 2, 1)) / 8.0
        if causal:
            mask = np.triu(np.full((count, length), -1e4, dtype="f4"), length - count + 1)
            logits = self.op("Add", logits, self.constant(mask))
            scores += mask
        weights = np.exp(scores - scores.max(axis=-1, keepdims=True))
        context = (weights / weights.sum(axis=-1, keepdims=True)) @ vr
        out = self.op("MatMul", self.op("Softmax", logits, axis=-1), v)
        out = self.op("Transpose", out, perm=[1, 0, 2])
        out = self.op("Reshape", out, self.constant([count, width]))
        return self.linear(out, context.transpose(1, 0, 2).reshape(count, width), width)

    def denoise(self, x, ref):
        # Fixed timestep modulation, one residual DiT block, one Euler step.
        h, y = x, ref
        for block in (self.attention, self.mlp):
            scale = self.rng.uniform(0.8, 1.2, ref.shape[-1]).astype("f4")
            shift = self.rng.uniform(-0.2, 0.2, ref.shape[-1]).astype("f4")
            norm = self.op("LayerNormalization", h, self.constant(scale), self.constant(shift),
                           axis=-1, epsilon=1e-5)
            z = (y - y.mean(axis=-1, keepdims=True)) / np.sqrt(y.var(axis=-1, keepdims=True) + 1e-5)
            delta, change = block(norm, z * scale + shift)
            h, y = self.op("Add", h, delta), y + change
        step = self.op("Mul", h, self.constant(np.float32(0.125)))
        return self.op("Sub", x, step), ref - y / 8.0

    def build(self, name):
        shape = {"dense-row": (1, 1024), "dense-batch": (128, 1024), "prefill": (128, 512),
                 "decode": (512, 512), "denoise": (256, 256)}[name]
        data = self.rng.standard_normal(shape).astype("f4")
        ref = data.astype("f8")
        if name.startswith("dense"):
            out, expected = self.mlp("x", ref)
        elif name == "denoise":
            out, expected = self.denoise("x", ref)
        else:
            out, expected = self.attention("x", ref, causal=True, decode=name == "decode")
        graph = helper.make_graph(self.nodes, name,
                                  [helper.make_tensor_value_info("x", TensorProto.FLOAT, shape)],
                                  [helper.make_tensor_value_info(out, TensorProto.FLOAT,
                                                                 expected.shape)], self.weights)
        model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", 17)], ir_version=9)
        onnx.checker.check_model(model)
        return model.SerializeToString(deterministic=True), data, expected.astype("f4")


def prepare(root, repeats):
    if len(repeats) != len(CASES) or any(n < 1 or n > 100000 for n in repeats):
        raise ValueError("specify one bounded repeat count per case")
    root.mkdir(parents=True, exist_ok=False)
    rng = np.random.default_rng(SEED)
    cases = []
    for name, repeat in zip(CASES, repeats):
        graph, data, expected = Graph(rng).build(name)
        case = dict(name=name, repeats=repeat, input_shape=data.shape, output_shape=expected.shape)
        for suffix, content in (("onnx", graph), ("input", data.astype("<f4").tobytes()),
                                ("output", expected.astype("<f4").tobytes())):
            (root / f"{name}.{suffix}").write_bytes(content)
            case[suffix] = "sha256:" + hashlib.sha256(content).hexdigest()
        cases.append(case)
    suite = dict(version=1, precision="FP32", seed=SEED, warmup=1, atol=0.0002, rtol=0.0005,
                 cases=cases)
    wire = json.dumps(suite, sort_keys=True, separators=(",", ":")).encode()
    (root / "suite.json").write_bytes(wire)
    print("sha256:" + hashlib.sha256(wire).hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--repeats", type=int, nargs=5, required=True, metavar=CASES)
    args = parser.parse_args()
    prepare(args.output, args.repeats)
