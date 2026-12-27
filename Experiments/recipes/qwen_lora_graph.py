"""Prepare the fixed-shape ONNX tail for the frozen Qwen3-0.6B-INT4 export."""

from __future__ import annotations

import hashlib
import json
from pathlib import Path

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper

BLOCK_TOKENS = 64


def load_frozen(asset_root: Path, up_down: bool = False,
                two_blocks: bool = False) -> dict[str, np.ndarray]:
    if up_down and two_blocks:
        raise ValueError("choose one Qwen LoRA target layout")
    # prepare-model-assets.py verifies the complete sidecar. Pin the graph that
    # defines its byte ranges and read just the tensors used by this tail.
    recipe = Path(__file__).with_name("qwen3-0.6b-int4.json")
    files = json.loads(recipe.read_text(encoding="utf-8"))["files"]
    graph = asset_root / files["canonicalGraph"]["path"]
    weights = asset_root / files["canonicalWeights"]["path"]
    if (graph.stat().st_size != files["canonicalGraph"]["bytes"] or
            weights.stat().st_size != files["canonicalWeights"]["bytes"]):
        raise ValueError("Qwen canonical model size differs from the pinned recipe")
    wire = graph.read_bytes()
    if hashlib.sha256(wire).hexdigest() != files["canonicalGraph"]["sha256"]:
        raise ValueError("Qwen canonical graph differs from the pinned recipe")
    model = onnx.load_model_from_string(wire)
    tensors = {tensor.name: tensor for tensor in model.graph.initializer}

    with weights.open("rb") as stream:
        def read(name: str, rows: slice = slice(None)) -> np.ndarray:
            tensor = tensors[name]
            if not tensor.external_data:
                # The 128-element Q/K RMSNorm vectors are inline in the pinned graph.
                array = numpy_helper.to_array(tensor)[rows]
                if not np.isfinite(array).all():
                    raise ValueError(f"non-finite Qwen tensor {name}")
                return array
            source = {entry.key: entry.value for entry in tensor.external_data}
            dtype = helper.tensor_dtype_to_np_dtype(tensor.data_type).newbyteorder("<")
            width = int(np.prod(tensor.dims[1:])) * dtype.itemsize
            size = width * tensor.dims[0]
            offset = int(source["offset"])
            if (source["location"] != weights.name or int(source["length"]) != size or
                    offset < 0 or offset + size > files["canonicalWeights"]["bytes"]):
                raise ValueError(f"invalid Qwen external tensor range for {name}")
            begin, end, _ = rows.indices(tensor.dims[0])
            stream.seek(offset + begin * width)
            data = stream.read((end - begin) * width)
            array = np.frombuffer(data, dtype).reshape(end - begin, *tensor.dims[1:])
            if not np.isfinite(array).all():
                raise ValueError(f"non-finite Qwen tensor {name}")
            return array

        result = {
            "norm": read("model.layers.28.final_norm_layernorm.weight"),
            # The LM head transposes the shared embedding. Tokens A..D are 32..35.
            "head": read("model.embed_tokens.weight", slice(32, 36)),
        }
        result["Wq"] = read("model.layers.27.mlp.down_proj.MatMul.weight_Q4")
        result["scales"] = read("model.layers.27.mlp.down_proj.MatMul.weight_scales")
        if up_down or two_blocks:
            result["upWq"] = read("model.layers.27.mlp.up_proj.MatMul.weight_Q4")
            result["upScales"] = read("model.layers.27.mlp.up_proj.MatMul.weight_scales")
        if two_blocks:
            for prefix, target in (("gate", "27.mlp.gate"), ("prev", "26.mlp.down"),
                                   ("prevUp", "26.mlp.up"), ("prevGate", "26.mlp.gate"),
                                   ("q", "27.attn.q"), ("k", "27.attn.k"),
                                   ("v", "27.attn.v"), ("o", "27.attn.o")):
                name = "model.layers." + target + "_proj.MatMul.weight_"
                result[prefix + "Wq"] = read(name + "Q4")
                result[prefix + "Scales"] = read(name + "scales")
            for key, layer in (("prevNorm", "26.post_attention_layernorm"),
                               ("inputNorm", "27.input_layernorm"),
                               ("postNorm", "27.post_attention_layernorm"),
                               ("qNorm", "27.attn.q_norm.layernorm"),
                               ("kNorm", "27.attn.k_norm.layernorm")):
                result[key] = read("model.layers." + layer + ".weight")
            for key in ("cos", "sin"):
                result[key] = read(key + "_cache", slice(BLOCK_TOKENS))
        return result


def _tail(frozen: dict[str, np.ndarray], training: bool) -> onnx.ModelProto:
    def port(name: str, *shape: int) -> onnx.ValueInfoProto:
        return helper.make_tensor_value_info(name, TensorProto.FLOAT, shape)

    up_down = "upWq" in frozen
    widths = [1024, 3072, 1024] if up_down else [3072, 1024]
    inputs = [port("X", 4, sum(widths))]
    if training:
        inputs.extend([port("Y", 4, 4), port("mask", 4, 1)])
    inputs.extend([port("A", 2, 3072), port("B", 1024, 2)])
    if up_down:
        inputs.extend([port("upA", 2, 1024), port("upB", 3072, 2)])
    constants = {
        **frozen,
        "widths": np.array(widths, dtype=np.int64),
        "alpha_over_rank": np.array([4 / 2], dtype=np.float32),
        "epsilon": np.array([1e-6], dtype=np.float32),
    }
    split = ["x", "gate", "h"] if up_down else ["u", "h"]
    nodes = [helper.make_node("Split", ["X", "widths"], split, name="split_X", axis=1)]

    def op(kind: str, output: str, *args: str, **attrs) -> None:
        nodes.append(helper.make_node(kind, args, [output], name=f"{kind}_{output}", **attrs))

    def adapt(prefix: str, source: str, base: str) -> None:
        op("Transpose", prefix + "AT", prefix + "A", perm=[1, 0])
        op("Transpose", prefix + "BT", prefix + "B", perm=[1, 0])
        op("MatMul", prefix + "low", source, prefix + "AT")
        op("MatMul", prefix + "delta", prefix + "low", prefix + "BT")
        op("Mul", prefix + "scaled", prefix + "delta", "alpha_over_rank")
        op("Add", prefix + "adapted", base, prefix + "scaled")

    if up_down:
        op("MatMulNBits", "up", "x", "upWq", "upScales", domain="com.microsoft",
           K=1024, N=3072, bits=4, block_size=32)
        adapt("up", "x", "up")
        op("Mul", "u", "gate", "upadapted")
    op("MatMulNBits", "down", "u", "Wq", "scales", domain="com.microsoft",
       K=3072, N=1024, bits=4, block_size=32)
    adapt("", "u", "down")
    op("Add", "z", "h", "adapted")
    op("Mul", "squared", "z", "z")
    op("ReduceMean", "mean_square", "squared", axes=[1], keepdims=1)
    op("Add", "stabilized", "mean_square", "epsilon")
    op("Sqrt", "rms", "stabilized")
    op("Div", "unit", "z", "rms")
    op("Mul", "hidden", "unit", "norm")
    op("Transpose", "headT", "head", perm=[1, 0])
    op("MatMul", "logits", "hidden", "headT")
    outputs = [port("logits", 4, 4)]

    if training:
        constants["axis0"] = np.array([0], dtype=np.int64)
        constants["axis1"] = np.array([1], dtype=np.int64)
        op("LogSoftmax", "logp", "logits", axis=1)
        op("Mul", "chosen", "Y", "logp")
        op("Neg", "nll", "chosen")
        op("ReduceSum", "row_loss", "nll", "axis1", keepdims=1)
        op("Mul", "masked", "row_loss", "mask")
        op("ReduceSum", "lossSum", "masked", "axis0", keepdims=0)

        # One-hot CE derivative, summed over valid rows by the two factor products.
        op("Softmax", "prob", "logits", axis=1)
        op("Sub", "error", "prob", "Y")
        op("Mul", "dLogits", "error", "mask")
        op("MatMul", "dHidden", "dLogits", "head")
        op("Mul", "dUnit", "dHidden", "norm")
        # For unit = z / rms, dz = (dUnit - unit * mean(unit * dUnit)) / rms.
        op("Mul", "product", "unit", "dUnit")
        op("ReduceMean", "mean_product", "product", axes=[1], keepdims=1)
        op("Mul", "correction", "unit", "mean_product")
        op("Sub", "centered", "dUnit", "correction")
        op("Div", "dZ", "centered", "rms")
        op("Mul", "dDelta", "dZ", "alpha_over_rank")
        op("Transpose", "dDeltaT", "dDelta", perm=[1, 0])
        op("MatMul", "dB", "dDeltaT", "low")
        op("MatMul", "dLow", "dDelta", "B")
        op("Transpose", "dLowT", "dLow", perm=[1, 0])
        op("MatMul", "dA", "dLowT", "u")
        outputs = [port("lossSum", 1), port("dA", 2, 3072), port("dB", 1024, 2)]

        if up_down:
            # Reuse the exact packed down weights. Each byte stores the lower
            # K index in its low nibble. Scales are per output and 32 inputs.
            constants["nibbles"] = np.array(
                [[(i & 15) - 8, (i >> 4) - 8] for i in range(256)], dtype=np.float32)
            constants["blocks"] = np.array([1024, 96, 32], dtype=np.int64)
            constants["scaleShape"] = np.array([1024, 96, 1], dtype=np.int64)
            constants["weightShape"] = np.array([1024, 3072], dtype=np.int64)
            op("Cast", "indices", "Wq", to=TensorProto.INT32)
            op("Gather", "pairs", "nibbles", "indices", axis=0)
            op("Reshape", "unpacked", "pairs", "blocks")
            op("Reshape", "blockScales", "scales", "scaleShape")
            op("Mul", "scaledBlocks", "unpacked", "blockScales")
            op("Reshape", "downWeight", "scaledBlocks", "weightShape")
            op("MatMul", "dFrozen", "dZ", "downWeight")
            op("MatMul", "dAdapter", "dLow", "A")
            op("Add", "dU", "dFrozen", "dAdapter")
            op("Mul", "dUp", "dU", "gate")
            op("Mul", "dUpDelta", "dUp", "alpha_over_rank")
            op("Transpose", "dUpDeltaT", "dUpDelta", perm=[1, 0])
            op("MatMul", "dupB", "dUpDeltaT", "uplow")
            op("MatMul", "dUpLow", "dUpDelta", "upB")
            op("Transpose", "dUpLowT", "dUpLow", perm=[1, 0])
            op("MatMul", "dupA", "dUpLowT", "x")
            outputs.extend([port("dupA", 2, 1024), port("dupB", 3072, 2)])

    intermediates = [port("down", 4, 1024)]
    if up_down:
        intermediates.append(port("up", 4, 3072))
    graph = helper.make_graph(
        nodes, "qwen3_lora_train" if training else "qwen3_lora_predict", inputs, outputs,
        initializer=[numpy_helper.from_array(value, key) for key, value in constants.items()],
        value_info=intermediates,
    )
    model = helper.make_model(graph, ir_version=7, opset_imports=[
        helper.make_opsetid("", 14), helper.make_opsetid("com.microsoft", 1)])
    onnx.checker.check_model(model, full_check=True)
    return model


def write_graphs(asset_root: Path, output: Path, up_down: bool = False,
                 two_blocks: bool = False, trim_padding: bool = False) -> None:
    """Write paired, self-contained FULL ONNX_SOURCE graphs for the installed probe."""
    frozen = load_frozen(asset_root, up_down, two_blocks)
    if two_blocks:
        from qwen_lora_blocks import block_tail
    output.mkdir(parents=True, exist_ok=True)
    for filename, training in (("train.onnx", True), ("predict.onnx", False)):
        model = (block_tail(frozen, training, BLOCK_TOKENS, trim_padding=training and trim_padding)
                 if two_blocks else _tail(frozen, training))
        if model.ByteSize() >= (16 if two_blocks else 8) << 20:
            raise ValueError(f"{filename} exceeds the training catalog size bound")
        onnx.save_model(model, output / filename)
