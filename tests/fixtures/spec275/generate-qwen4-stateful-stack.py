import sys
import numpy as np
import onnx
import onnxruntime as ort
import torch
from onnx import helper, TensorProto
from transformers import AutoConfig, Qwen4MoeForCausalLM
from transformers.cache_utils import DynamicCache, LinearAttentionLayer, LinearAttentionAndFullAttentionLayer

cfg = AutoConfig.from_pretrained(
    sys.argv[1])
t = cfg.text_config
for key, value in dict(
        num_hidden_layers=40, hidden_size=64, num_attention_heads=8,
        num_key_value_heads=1, head_dim=8, linear_key_head_dim=4,
        linear_value_head_dim=4, linear_num_key_heads=4,
        linear_num_value_heads=8, num_experts=8, num_experts_per_tok=2,
        moe_intermediate_size=16, shared_expert_intermediate_size=16,
        ple_embed_dim=128, vocab_size=256, ple_layer_ids=[2],
        ngram_vocab_size_base=10000, max_position_embeddings=128,
        indexer_budget=8, indexer_compress_ratio=4).items():
    setattr(t, key, value)
t.layer_types = [
    "full_attention" if (index + 1) % 4 == 0 else "linear_attention"
    for index in range(40)
]
torch.manual_seed(11)
model = Qwen4MoeForCausalLM(t).eval()
layers = model.model.layers
for layer in layers:
    if layer.layer_type == "full_attention":
        layer.self_attn.indexer.forward = lambda *args, **kwargs: torch.ones_like(args[2]).bool()
H, S, C = 64, 4, 256
h1 = torch.randn(1, 1, 4 * H)
h2 = torch.randn(1, 1, 4 * H)
ids1 = torch.tensor([[5]])
ids2 = torch.tensor([[6]])
cos = torch.ones(1, 2, 8)
sin = torch.zeros(1, 2, 8)
mask1 = torch.ones(1, 1, 1, 1, dtype=torch.bool)
mask2 = torch.ones(1, 1, 1, 2, dtype=torch.bool)
cache = DynamicCache()
cache.layers = [LinearAttentionAndFullAttentionLayer(number_of_states=3) for _ in range(40)]
with torch.no_grad():
    out = []
    for step, (h, ids, mask) in enumerate([
            (h1, ids1, mask1), (h2, ids2, mask2)]):
        hidden = h
        for layer in layers:
            hidden = layer(hidden, (cos[:, :1] if step == 0 else cos,
                                   sin[:, :1] if step == 0 else sin),
                           mask, cache=cache,
                           ple_input_ids=ids if layer.ple is not None else None)
        out.append(hidden.reshape(S, H))


def f32(name, array):
    return helper.make_tensor(name, TensorProto.FLOAT, list(array.shape),
                              array.flatten().tolist())


def bf16(name, array):
    bits = ((array.astype(np.float32).view(np.uint32) + 0x8000) & 0xffff0000) >> 16
    tensor = onnx.TensorProto()
    tensor.name = name
    tensor.data_type = TensorProto.BFLOAT16
    tensor.dims.extend(list(array.shape))
    tensor.raw_data = bits.astype("<u2").tobytes()
    return tensor


inits = [
    helper.make_tensor("hcfg", TensorProto.INT64, [5], [5, 1, S, H, 256]),
    helper.make_tensor("ecfg", TensorProto.INT64, [4], [4, 1, S, H]),
]
nodes = []
graph_inputs = [helper.make_tensor_value_info("h0", TensorProto.FLOAT, [S, H]),
                helper.make_tensor_value_info("ids", TensorProto.INT64, [1]),
                helper.make_tensor_value_info("ctx", TensorProto.INT64, [2])]
graph_outputs = [helper.make_tensor_value_info("y", TensorProto.FLOAT, [S, H]),
                 helper.make_tensor_value_info("ctx_next", TensorProto.INT64, [2])]
cur = "h0"
state_inits = []
state_outs = []


def add_hc(prefix, sd, source):
    inits.append(f32(prefix + "norm", sd["hc_norm.weight"].numpy()))
    inits.append(f32(prefix + "down", sd["input_mix_weight_down.weight"].numpy()))
    inits.append(f32(prefix + "up", sd["input_mix_weight_up.weight"].numpy()))
    inits.append(f32(prefix + "block", sd["block_inject_weight.weight"].numpy()))
    inits.append(helper.make_tensor(prefix + "inj", TensorProto.FLOAT, [1], [1.0]))
    nodes.append(helper.make_node(
        "HcMix", [source, prefix + "norm", prefix + "down", prefix + "up",
                  prefix + "block", prefix + "inj", "hcfg"],
        [prefix + "mixed", prefix + "injout"], domain="ndnsf.qwen4"))
    return prefix + "mixed", prefix + "injout"


for index, layer in enumerate(layers):
    prefix = f"l{index}_"
    source = cur
    if layer.ple is not None:
        ple = layer.ple
        sd = ple.state_dict()
        inits += [
            bf16(prefix + "table", sd["ple_embedding.ngram_embedding.weight"].numpy()),
            f32(prefix + "pk", sd["key_proj.weight"].numpy()),
            f32(prefix + "pv", sd["value_proj.weight"].numpy()),
            f32(prefix + "pnk", sd["norm_key.weight"].numpy()),
            f32(prefix + "pnq", sd["norm_query.weight"].numpy()),
            f32(prefix + "pnc", sd["norm_conv.weight"].numpy()),
            f32(prefix + "pc", sd["conv1d.weight"].numpy().reshape(C, 4)),
            helper.make_tensor(prefix + "pncfg", TensorProto.INT64, [8],
                               [256, 248044, 10000, 3, 8, 0, 1234, 0]),
            helper.make_tensor(prefix + "plcfg", TensorProto.INT64, [3], [1, S, H]),
        ]
        graph_inputs.append(helper.make_tensor_value_info(prefix + "pcs", TensorProto.FLOAT, [C * 9]))
        nodes.append(helper.make_node(
            "PleNgramContext", ["ids", "ctx", prefix + "pncfg"], [prefix + "nids"],
            domain="ndnsf.qwen4"))
        nodes.append(helper.make_node(
            "PleLayer", [source, prefix + "nids", prefix + "table", prefix + "pk",
                         prefix + "pv", prefix + "pnk", prefix + "pnq",
                         prefix + "pnc", prefix + "pc", prefix + "pcs",
                         prefix + "plcfg"],
            [prefix + "pleout", prefix + "pcs2"], domain="ndnsf.qwen4"))
        nodes.append(helper.make_node("Add", [source, prefix + "pleout"], [prefix + "pleh"]))
        graph_outputs.append(helper.make_tensor_value_info(prefix + "pcs2", TensorProto.FLOAT, [C * 9]))
        source = prefix + "pleh"
    mixed, inj = add_hc(prefix + "a_", layer.attn_hyper_connection.state_dict(), source)
    if layer.layer_type == "linear_attention":
        sd = layer.linear_attn.state_dict()
        inits += [
            f32(prefix + "gq", sd["in_proj_qkv.weight"].numpy()),
            f32(prefix + "gz", sd["in_proj_z.weight"].numpy()),
            f32(prefix + "gb", sd["in_proj_b.weight"].numpy()),
            f32(prefix + "ga", sd["in_proj_a.weight"].numpy()),
            f32(prefix + "gc", sd["conv1d.weight"].numpy().reshape(64, 4)),
            f32(prefix + "go", sd["out_proj.weight"].numpy()),
            f32(prefix + "gng", sd["norm.weight"].numpy()),
            f32(prefix + "gal", sd["A_log"].numpy()),
            f32(prefix + "gdt", sd["dt_bias"].numpy()),
            helper.make_tensor(prefix + "gcfg", TensorProto.INT64, [6], [5, H, 4, 8, 4, 4]),
        ]
        graph_inputs.append(helper.make_tensor_value_info(prefix + "gcs", TensorProto.FLOAT, [64 * 3]))
        graph_inputs.append(helper.make_tensor_value_info(prefix + "grs", TensorProto.FLOAT, [8 * 4 * 4]))
        nodes.append(helper.make_node(
            "GatedDelta", [mixed, prefix + "gq", prefix + "gz", prefix + "gb",
                           prefix + "ga", prefix + "gc", prefix + "go", prefix + "gng",
                           prefix + "gal", prefix + "gdt", prefix + "gcs", prefix + "grs",
                           prefix + "gcfg"],
            [prefix + "sub", prefix + "gcs2", prefix + "grs2"], domain="ndnsf.qwen4"))
        graph_outputs.append(helper.make_tensor_value_info(prefix + "gcs2", TensorProto.FLOAT, [64 * 3]))
        graph_outputs.append(helper.make_tensor_value_info(prefix + "grs2", TensorProto.FLOAT, [8 * 4 * 4]))
    else:
        sd = layer.self_attn.state_dict()
        inits += [
            f32(prefix + "aq", sd["q_proj.weight"].numpy()),
            f32(prefix + "ak", sd["k_proj.weight"].numpy()),
            f32(prefix + "av", sd["v_proj.weight"].numpy()),
            f32(prefix + "ao", sd["o_proj.weight"].numpy()),
            f32(prefix + "aqn", sd["q_norm.weight"].numpy()),
            f32(prefix + "akn", sd["k_norm.weight"].numpy()),
            f32(prefix + "acos", np.ones(8, dtype=np.float32)),
            f32(prefix + "asin", np.zeros(8, dtype=np.float32)),
            helper.make_tensor(prefix + "acfg", TensorProto.INT64, [5], [5, H, 8, 1, 8]),
        ]
        graph_inputs.append(helper.make_tensor_value_info(prefix + "sel", TensorProto.INT64, [2]))
        graph_inputs.append(helper.make_tensor_value_info(prefix + "ck", TensorProto.FLOAT, [None, 8]))
        graph_inputs.append(helper.make_tensor_value_info(prefix + "cv", TensorProto.FLOAT, [None, 8]))
        nodes.append(helper.make_node(
            "Attention", [mixed, prefix + "aq", prefix + "ak", prefix + "av",
                          prefix + "ao", prefix + "aqn", prefix + "akn",
                          prefix + "acos", prefix + "asin", prefix + "ck", prefix + "cv",
                          prefix + "sel", prefix + "acfg"],
            [prefix + "sub", prefix + "ck2", prefix + "cv2"], domain="ndnsf.qwen4"))
        graph_outputs.append(helper.make_tensor_value_info(prefix + "ck2", TensorProto.FLOAT, [None, 8]))
        graph_outputs.append(helper.make_tensor_value_info(prefix + "cv2", TensorProto.FLOAT, [None, 8]))
    nodes.append(helper.make_node("HcExpand", [source, prefix + "sub", inj, "ecfg"],
                                  [prefix + "h1"], domain="ndnsf.qwen4"))
    mixed2, inj2 = add_hc(prefix + "m_", layer.mlp_hyper_connection.state_dict(),
                          prefix + "h1")
    sd = layer.mlp.state_dict()
    inits += [
        f32(prefix + "mr", sd["gate.weight"].numpy()),
        f32(prefix + "mgu", sd["experts.gate_up_proj"].numpy()),
        f32(prefix + "md", sd["experts.down_proj"].numpy()),
        f32(prefix + "msg", sd["shared_expert.gate_proj.weight"].numpy()),
        f32(prefix + "msu", sd["shared_expert.up_proj.weight"].numpy()),
        f32(prefix + "msd", sd["shared_expert.down_proj.weight"].numpy()),
        f32(prefix + "mg", sd["shared_expert_gate.weight"].numpy().reshape(-1)),
        helper.make_tensor(prefix + "mcfg", TensorProto.INT64, [8], [8, 1, H, 16, 8, 2, 0, 16]),
    ]
    nodes.append(helper.make_node(
        "MoeForward", [mixed2, prefix + "mr", prefix + "mgu", prefix + "md",
                       prefix + "msg", prefix + "msu", prefix + "mcfg",
                       prefix + "msd", prefix + "mg"],
        [prefix + "moe"], domain="ndnsf.qwen4"))
    nodes.append(helper.make_node("HcExpand", [prefix + "h1", prefix + "moe", inj2, "ecfg"],
                                  [prefix + "out"], domain="ndnsf.qwen4"))
    cur = prefix + "out"

nodes.append(helper.make_node("Identity", [cur], ["y"]))
nodes.append(helper.make_node("Identity", ["ids"], ["ctx_next_raw"]))
# ctx_next = [previous ctx[1], ids] via two Gather/Concat
inits.append(helper.make_tensor("idx0", TensorProto.INT64, [1], [0]))
nodes.append(helper.make_node("Concat", ["ctx", "ids"], ["ctxcat"], axis=0))
nodes.append(helper.make_node("Gather", ["ctxcat", "idx1"], ["ctx_next"], axis=0))
inits.append(helper.make_tensor("idx1", TensorProto.INT64, [2], [1, 2]))
graph = helper.make_graph(nodes, "stateful_stack", graph_inputs, graph_outputs, inits)
m = helper.make_model(graph, opset_imports=[
    helper.make_opsetid("", 17), helper.make_opsetid("ndnsf.qwen4", 1)])
onnx.save(m, sys.argv[2])
options = ort.SessionOptions()
options.register_custom_ops_library(
    sys.argv[3])
session = ort.InferenceSession(
    sys.argv[2], options,
    providers=["CPUExecutionProvider"])
# feeds
feed = {"h0": h1.reshape(S, H).numpy(), "ids": np.array([5], dtype=np.int64),
        "ctx": np.array([248044, 248044], dtype=np.int64)}
for layer_index, layer in enumerate(layers):
    prefix = f"l{layer_index}_"
    if layer.ple is not None:
        feed[prefix + "pcs"] = np.zeros(C * 9, dtype=np.float32)
    if layer.layer_type == "linear_attention":
        feed[prefix + "gcs"] = np.zeros(64 * 3, dtype=np.float32)
        feed[prefix + "grs"] = np.zeros(8 * 4 * 4, dtype=np.float32)
    else:
        feed[prefix + "sel"] = np.array([0, 0], dtype=np.int64)
        feed[prefix + "ck"] = np.zeros((0, 8), dtype=np.float32)
        feed[prefix + "cv"] = np.zeros((0, 8), dtype=np.float32)
out_names = [o.name for o in graph_outputs]
res1 = session.run(out_names, feed)
print("step1", float(np.max(np.abs(res1[0] - out[0].numpy()))))
feed2 = dict(feed)
feed2["h0"] = h2.reshape(S, H).numpy()
feed2["ids"] = np.array([6], dtype=np.int64)
feed2["ctx"] = res1[-1]
for name, value in zip(out_names, res1):
    if name.endswith("2"):
        feed2[name[:-1]] = value
    elif name == "ctx_next":
        feed2["ctx"] = value
for layer_index, layer in enumerate(layers):
    if layer.layer_type == "full_attention":
        feed2[f"l{layer_index}_sel"] = np.array([0, 1], dtype=np.int64)
res2 = session.run(out_names, feed2)
print("step2", float(np.max(np.abs(res2[0] - out[1].numpy()))))
