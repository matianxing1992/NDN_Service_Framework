"""Fixed Qwen3 blocks 26–27 with two trainable down projections."""

from __future__ import annotations

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper


def block_tail(frozen: dict[str, np.ndarray], training: bool, tokens: int,
               trim_padding: bool = False) -> onnx.ModelProto:
    """Differentiate the final query through all valid keys, values and residuals."""
    def port(name, *dims):
        return helper.make_tensor_value_info(name, TensorProto.FLOAT, dims)

    batch = "active_batch" if trim_padding else 4
    rows = "active_tokens" if trim_padding else 4 * tokens
    inputs = [port("X", 4, tokens * 1024 + 1)]
    if training:
        inputs.extend([port("Y", 4, 4), port("mask", 4, 1)])
    inputs.extend([port("A", 2, 3072), port("B", 1024, 2),
                   port("prevA", 2, 3072), port("prevB", 1024, 2)])
    constants = {
        **frozen,
        "widths": np.array([tokens * 1024, 1], dtype=np.int64),
        "positions": np.arange(tokens, dtype=np.float32)[None, :],
        "zero": np.array([0], dtype=np.float32),
        "one": np.array([1], dtype=np.float32),
        "epsilon": np.array([1e-6], dtype=np.float32),
        "scale": np.array([128 ** -0.5], dtype=np.float32),
        "negative": np.array([-1e30], dtype=np.float32),
        "alpha_over_rank": np.array([2], dtype=np.float32),
        "axis1": np.array([1], dtype=np.int64),
    }
    nodes = []
    intermediates = []

    def op(kind, name, *args, **attrs):
        nodes.append(helper.make_node(kind, args, [name], name=f"{kind}_{name}", **attrs))
        return name

    def reshape(name, value, *dims):
        # One leading dimension can be inferred from the selected row count.
        if isinstance(dims[0], str):
            dims = (-1, *dims[1:])
        key = "shape_" + "_".join(map(str, dims))
        constants[key] = np.array(dims, dtype=np.int64)
        return op("Reshape", name, value, key)

    def project(name, source, prefix, count):
        packed = prefix + "Wq"
        scales = prefix + "Scales" if prefix else "scales"
        n, blocks, _ = frozen[packed].shape
        op("MatMulNBits", name, source, packed, scales, domain="com.microsoft",
           K=blocks * 32, N=n, bits=4, block_size=32)
        intermediates.append(port(name, count, n))

    def rms(name, source, weight):
        op("Mul", name + "Square", source, source)
        op("ReduceMean", name + "Mean", name + "Square", axes=[-1], keepdims=1)
        op("Add", name + "Stable", name + "Mean", "epsilon")
        op("Sqrt", name + "Rms", name + "Stable")
        op("Div", name + "Unit", source, name + "Rms")
        op("Mul", name, name + "Unit", weight)

    def mlp(prefix, source, count):
        gate, up = ("prevGate", "prevUp") if prefix else ("gate", "up")
        u, down = ("prevU", "prevDown") if prefix else ("u", "down")
        project(gate, source, gate, count)
        project(up, source, up, count)
        # The CPU Sigmoid kernel rounds small negative-tail probabilities to zero.
        # Keep them in the numerator and exponentiate only nonpositive values.
        op("Abs", gate + "Abs", gate)
        op("Neg", gate + "Neg", gate + "Abs")
        op("Exp", gate + "Exp", gate + "Neg")
        op("Less", gate + "Negative", gate, "zero")
        op("Where", gate + "Num", gate + "Negative", gate + "Exp", "one")
        op("Add", gate + "Den", gate + "Exp", "one")
        op("Div", prefix + "sigmoid", gate + "Num", gate + "Den")
        op("Mul", prefix + "silu", gate, prefix + "sigmoid")
        op("Mul", u, prefix + "silu", up)
        project(down, u, prefix, count)
        op("Transpose", prefix + "AT", prefix + "A", perm=[1, 0])
        op("Transpose", prefix + "BT", prefix + "B", perm=[1, 0])
        op("MatMul", prefix + "low", u, prefix + "AT")
        op("MatMul", prefix + "delta", prefix + "low", prefix + "BT")
        op("Mul", prefix + "scaled", prefix + "delta", "alpha_over_rank")
        op("Add", prefix + "adapted", down, prefix + "scaled")

    def rotate(name, source, table, inverse=False):
        # Qwen uses split halves. The adjoint changes the sign of sin only.
        a, b = name + "First", name + "Second"
        nodes.append(helper.make_node("Split", [source], [a, b], name="split_" + name, axis=-1))
        op("Mul", name + "AC", a, table + "Cos")
        op("Mul", name + "BS", b, table + "Sin")
        op("Mul", name + "BC", b, table + "Cos")
        op("Mul", name + "AS", a, table + "Sin")
        op("Add" if inverse else "Sub", name + "L", name + "AC", name + "BS")
        op("Sub" if inverse else "Add", name + "R", name + "BC", name + "AS")
        op("Concat", name, name + "L", name + "R", axis=-1)

    def last(name, source):
        reshape(name + "Rows", source, batch, tokens, 1024)
        op("Mul", name + "Selected", name + "Rows", "selector")
        op("ReduceSum", name, name + "Selected", "axis1", keepdims=0)

    x, y, mask = "X", "Y", "mask"
    if trim_padding:
        # Keep through the last live row, including any holes. For an empty mask
        # keep one zero-weight row so the attention and reductions stay defined.
        constants["rowEnds"] = np.arange(1, 5, dtype=np.int64)[:, None]
        constants["minRows"] = np.array([1], dtype=np.int64)
        op("Cast", "liveSamples", mask, to=TensorProto.BOOL)
        op("Where", "ends", "liveSamples", "rowEnds", "minRows")
        op("ReduceMax", "end", "ends", axes=[0], keepdims=0)
        x, y, mask = (op("Slice", "active" + name, name, "axis0", "end", "axis0")
                      for name in (x, y, mask))
    nodes.append(helper.make_node("Split", [x, "widths"], ["flat", "length"], name="split_X",
                                  axis=1))

    # An empty batch slot has mask=0. Give it a single zero key so its
    # softmax and the corresponding backward pass are always well defined.
    op("Max", "safeLength", "length", "one")
    op("Sub", "lastIndex", "safeLength", "one")
    op("Equal", "isLast", "positions", "lastIndex")
    op("Cast", "lastMask", "isLast", to=TensorProto.FLOAT)
    reshape("selector", "lastMask", batch, tokens, 1)
    op("Less", "valid", "positions", "safeLength")
    reshape("validKeys", "valid", batch, 1, 1, tokens)
    op("Less", "live", "positions", "length")
    reshape("validRows", "live", rows, 1)
    reshape("padded", "flat", rows, 1024)
    op("Where", "h26", "validRows", "padded", "zero")
    rms("prevX", "h26", "prevNorm")
    mlp("prev", "prevX", rows)
    op("Add", "h27", "h26", "prevadapted")
    rms("attnX", "h27", "inputNorm")
    last("attnLast", "attnX")
    last("residual", "h27")

    # One [2,128] query matrix per KV head. This groups the 16 contiguous
    # query heads in pairs without duplicating any of the 8 KV heads.
    project("q", "attnLast", "q", batch)
    project("k", "attnX", "k", rows)
    project("v", "attnX", "v", rows)
    reshape("qHeads", "q", batch, 8, 2, 128)
    reshape("kHeads", "k", batch, tokens, 8, 128)
    reshape("vHeads", "v", batch, tokens, 8, 128)
    rms("qUnitScaled", "qHeads", "qNorm")
    rms("kUnitScaled", "kHeads", "kNorm")
    for trig in ("cos", "sin"):
        table = trig.capitalize()
        op("MatMul", "last" + table, "lastMask", trig)
        reshape("q" + table, "last" + table, batch, 1, 1, 64)
        reshape("k" + table, trig, 1, tokens, 1, 64)
    rotate("query", "qUnitScaled", "q")
    rotate("rotatedK", "kUnitScaled", "k")
    op("Transpose", "keyT", "rotatedK", perm=[0, 2, 3, 1])
    op("Transpose", "value", "vHeads", perm=[0, 2, 1, 3])
    op("MatMul", "dots", "query", "keyT")
    op("Mul", "scaledScores", "dots", "scale")
    op("Where", "scores", "validKeys", "scaledScores", "negative")
    op("Softmax", "attention", "scores", axis=-1)
    op("MatMul", "heads", "attention", "value")
    reshape("context", "heads", batch, 2048)
    project("o", "context", "o", batch)
    op("Add", "h", "residual", "o")
    rms("x", "h", "postNorm")
    mlp("", "x", batch)
    op("Add", "z", "h", "adapted")
    rms("hidden", "z", "norm")
    op("Transpose", "headT", "head", perm=[1, 0])
    op("MatMul", "logits", "hidden", "headT")
    outputs = [port("logits", 4, 4)]

    if training:
        constants["axis0"] = np.array([0], dtype=np.int64)
        constants["lastAxis"] = np.array([-1], dtype=np.int64)
        constants["nibbles"] = np.array(
            [[(i & 15) - 8, (i >> 4) - 8] for i in range(256)], dtype=np.float32)

        def input_grad(name, dy, prefix):
            # MatMulNBits packs the smaller K index in the low nibble.
            packed = prefix + "Wq"
            scales = prefix + "Scales" if prefix else "scales"
            n, blocks, _ = frozen[packed].shape
            op("Cast", name + "Indices", packed, to=TensorProto.INT32)
            op("Gather", name + "Pairs", "nibbles", name + "Indices", axis=0)
            reshape(name + "Blocks", name + "Pairs", n, blocks, 32)
            reshape(name + "Scales", scales, n, blocks, 1)
            op("Mul", name + "Weights", name + "Blocks", name + "Scales")
            reshape(name + "Matrix", name + "Weights", n, blocks * 32)
            op("MatMul", name, dy, name + "Matrix")

        def rms_grad(name, dy, forward, weight):
            op("Mul", name + "DUnit", dy, weight)
            op("Mul", name + "Dot", forward + "Unit", name + "DUnit")
            op("ReduceMean", name + "Mean", name + "Dot", axes=[-1], keepdims=1)
            op("Mul", name + "Correction", forward + "Unit", name + "Mean")
            op("Sub", name + "Centered", name + "DUnit", name + "Correction")
            op("Div", name, name + "Centered", forward + "Rms")

        def adapter_grad(prefix, dy, source):
            d = "d" + prefix
            op("Mul", d + "Delta", dy, "alpha_over_rank")
            op("Transpose", d + "DeltaT", d + "Delta", perm=[1, 0])
            op("MatMul", d + "B", d + "DeltaT", prefix + "low")
            op("MatMul", d + "Low", d + "Delta", prefix + "B")
            op("Transpose", d + "LowT", d + "Low", perm=[1, 0])
            op("MatMul", d + "A", d + "LowT", source)

        def scatter_last(name, dy):
            reshape(name + "Last", dy, batch, 1, 1024)
            op("Mul", name + "Rows", name + "Last", "selector")
            reshape(name, name + "Rows", rows, 1024)

        op("LogSoftmax", "logp", "logits", axis=1)
        op("Mul", "chosen", y, "logp")
        op("Neg", "nll", "chosen")
        op("ReduceSum", "rowLoss", "nll", "axis1", keepdims=1)
        op("Mul", "masked", "rowLoss", mask)
        op("ReduceSum", "lossSum", "masked", "axis0", keepdims=0)
        op("Softmax", "prob", "logits", axis=1)
        op("Sub", "error", "prob", y)
        op("Mul", "dLogits", "error", mask)
        op("MatMul", "dHidden", "dLogits", "head")
        rms_grad("dZ", "dHidden", "hidden", "norm")
        adapter_grad("", "dZ", "u")
        input_grad("dFrozen", "dZ", "")
        op("MatMul", "dAdapter", "dLow", "A")
        op("Add", "dU", "dFrozen", "dAdapter")
        op("Mul", "dUp", "dU", "silu")
        op("Mul", "dSilu", "dU", "up")
        op("Sub", "complement", "one", "sigmoid")
        op("Mul", "siluTerm", "silu", "complement")
        op("Add", "siluSlope", "sigmoid", "siluTerm")
        op("Mul", "dGate", "dSilu", "siluSlope")
        input_grad("dXUp", "dUp", "up")
        input_grad("dXGate", "dGate", "gate")
        op("Add", "dX", "dXUp", "dXGate")
        rms_grad("dMlp", "dX", "x", "postNorm")
        op("Add", "dH", "dZ", "dMlp")
        input_grad("dContext", "dH", "o")

        # Batched products sum the two query-head contributions for each KV head.
        reshape("dHeads", "dContext", batch, 8, 2, 128)
        op("Transpose", "attentionT", "attention", perm=[0, 1, 3, 2])
        op("MatMul", "dValue", "attentionT", "dHeads")
        op("Transpose", "dVHeads", "dValue", perm=[0, 2, 1, 3])
        reshape("dV", "dVHeads", rows, 1024)
        op("Transpose", "valueT", "value", perm=[0, 1, 3, 2])
        op("MatMul", "dAttention", "dHeads", "valueT")
        op("Mul", "weighted", "attention", "dAttention")
        op("ReduceSum", "expectation", "weighted", "lastAxis", keepdims=1)
        op("Sub", "centered", "dAttention", "expectation")
        op("Mul", "dScores", "attention", "centered")
        op("Mul", "dDots", "dScores", "scale")
        op("Transpose", "key", "keyT", perm=[0, 1, 3, 2])
        op("MatMul", "dQuery", "dDots", "key")
        op("Transpose", "dDotsT", "dDots", perm=[0, 1, 3, 2])
        op("MatMul", "dKey", "dDotsT", "query")
        op("Transpose", "dRotatedK", "dKey", perm=[0, 2, 1, 3])
        rotate("dQNorm", "dQuery", "q", inverse=True)
        rotate("dKNorm", "dRotatedK", "k", inverse=True)
        rms_grad("dQHeads", "dQNorm", "qUnitScaled", "qNorm")
        rms_grad("dKHeads", "dKNorm", "kUnitScaled", "kNorm")
        reshape("dQ", "dQHeads", batch, 2048)
        reshape("dK", "dKHeads", rows, 1024)
        input_grad("dAttnLast", "dQ", "q")
        input_grad("dAttnK", "dK", "k")
        input_grad("dAttnV", "dV", "v")
        scatter_last("dAttnQ", "dAttnLast")
        op("Add", "dAttnKV", "dAttnK", "dAttnV")
        op("Add", "dAttnX", "dAttnQ", "dAttnKV")
        rms_grad("dInput", "dAttnX", "attnX", "inputNorm")
        scatter_last("dResidual", "dH")
        op("Add", "dPrevDown", "dInput", "dResidual")
        adapter_grad("prev", "dPrevDown", "prevU")
        outputs = [port("lossSum", 1), port("dA", 2, 3072), port("dB", 1024, 2),
                   port("dprevA", 2, 3072), port("dprevB", 1024, 2)]

    graph_name = "qwen3_lora_train" if training else "qwen3_lora_predict"
    if trim_padding:
        graph_name += "_trimmed"
    graph = helper.make_graph(
        nodes, graph_name, inputs, outputs,
        initializer=[numpy_helper.from_array(value, key) for key, value in constants.items()],
        value_info=intermediates)
    model = helper.make_model(graph, ir_version=7, opset_imports=[
        helper.make_opsetid("", 14), helper.make_opsetid("com.microsoft", 1)])
    onnx.checker.check_model(model, full_check=True)
    return model
