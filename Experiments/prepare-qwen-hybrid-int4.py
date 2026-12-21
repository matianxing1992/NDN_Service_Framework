#!/usr/bin/env python3
"""Export a Qwen3.5-family text decoder as one CPU W4A32 ONNX package."""

import argparse
import hashlib
import json
import math
from pathlib import Path

import numpy as np
import onnx
from onnx import helper as oh, TensorProto as T, numpy_helper


BLOCK = 128
TOY = dict(hidden_size=128, intermediate_size=640, num_attention_heads=8,
           num_key_value_heads=4, head_dim=64, linear_num_key_heads=5,
           linear_num_value_heads=15, linear_key_head_dim=128, linear_value_head_dim=128,
           linear_conv_kernel_dim=4, layer_types=["linear_attention", "full_attention"],
           vocab_size=256, num_hidden_layers=2, rms_norm_eps=1e-6, hidden_act="silu",
           attn_output_gate=True, rope_parameters=dict(rope_theta=10000000, partial_rotary_factor=.5),
           max_position_embeddings=128)


def sha256(path):
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(4 << 20), b""):
            result.update(chunk)
    return result.hexdigest()


def pack_rows(rows):
    """Symmetric INT4, low nibble first. Missing zero_points means 8 in MatMulNBits."""
    if rows.ndim != 2 or rows.shape[1] % BLOCK or not np.isfinite(rows).all():
        raise ValueError("expected finite whole quantization blocks")
    x = rows.reshape(len(rows), -1, BLOCK)
    scales = np.abs(x).max(axis=-1) / np.float32(7)
    scales[scales == 0] = 1
    q = (np.rint(x / scales[..., None]).clip(-7, 7) + 8).astype(np.uint8)
    return q[..., ::2] | (q[..., 1::2] << 4), scales


class Weights:
    """Read only requested text tensors from the indexed checkpoint."""

    def __init__(self, root):
        self.root = root
        self.headers = {}
        if root is not None:
            self.index = json.loads((root / "model.safetensors.index.json").read_text())["weight_map"]

    def __call__(self, key, shape):
        if self.root is None:
            seed = int(hashlib.sha256(key.encode()).hexdigest()[:8], 16)
            random = np.random.default_rng(seed)
            return random.normal(0, .035, shape).astype("<f4")
        name = key if key == "lm_head.weight" else "model.language_model." + key
        path = (self.root / self.index[name]).resolve()
        if path.parent != self.root:
            raise ValueError("invalid checkpoint path")
        if path not in self.headers:
            with path.open("rb") as stream:
                length = int.from_bytes(stream.read(8), "little")
                if not 0 < length <= 100_000_000:
                    raise ValueError("invalid safetensors header")
                self.headers[path] = (8 + length, json.loads(stream.read(length)))
        offset, header = self.headers[path]
        field = header[name]
        begin, end = field["data_offsets"]
        dtype = {"BF16": "<u2", "F16": "<f2", "F32": "<f4"}[field["dtype"]]
        if (tuple(field["shape"]) != shape or end - begin != math.prod(shape) * np.dtype(dtype).itemsize
                or begin < 0 or offset + end > path.stat().st_size):
            raise ValueError("invalid checkpoint tensor " + name)
        return np.memmap(path, dtype=dtype, offset=offset + begin, shape=shape, mode="r")


def fp32(data):
    if data.dtype == np.dtype("<u2"):
        return (data.astype("<u4") << 16).view("<f4")
    return data.astype("<f4", copy=False)


class Decoder:
    def __init__(self, config, weights, sidecar):
        self.c, self.weights, self.file = config, weights, sidecar
        self.nodes, self.inputs, self.outputs, self.values, self.initializers = [], [], [], [], []
        self.hidden = config["hidden_size"]
        self.width = [1, "sequence", self.hidden]
        self.prefix = "/model/"
        self.layer = None
        self.epsilon = float(config["rms_norm_eps"])

    def tensor(self, name, array):
        self.initializers.append(numpy_helper.from_array(np.asarray(array), name))
        return name

    def external(self, name, dims, dtype, chunks):
        offset = self.file.tell()
        for chunk in chunks:
            self.file.write(chunk.tobytes(order="C"))
        size = self.file.tell() - offset
        if size != math.prod(dims) * (4 if dtype == T.FLOAT else 1):
            raise ValueError("initializer length mismatch " + name)
        t = T(name=name, dims=dims, data_type=dtype, data_location=T.EXTERNAL)
        for key, value in (("location", Path(self.file.name).name), ("offset", offset),
                           ("length", size)):
            t.external_data.add(key=key, value=str(value))
        self.initializers.append(t)
        return name

    def op(self, kind, *args, label=None, domain="", outputs=None, **attrs):
        name = self.prefix + (label or kind + "_" + str(len(self.nodes)))
        result = outputs or [name + "/output_0"]
        self.nodes.append(oh.make_node(kind, args, result, name=name, domain=domain, **attrs))
        return result[0]

    def info(self, name, shape, dtype=T.FLOAT):
        self.values.append(oh.make_tensor_value_info(name, dtype, shape))
        return name

    def reshape(self, x, dims):
        return self.op("Reshape", x, self.tensor(self.prefix + "shape_" + str(len(self.nodes)),
                                                 np.asarray(dims, "<i8")))

    def norm(self, x, key, size, offset=1, label=None):
        weight = fp32(self.weights(key, (size,))) + np.float32(offset)
        return self.op("SimplifiedLayerNormalization", x, self.tensor("model." + key, weight),
                       epsilon=self.epsilon, axis=-1, label=label)

    def project(self, x, name, rows):
        n, k = rows.shape
        base = "model.layers.%d." % self.layer + name + ".MatMul.weight"
        if name == "lm_head":
            base = "lm_head.MatMul.weight"
        scales = np.empty((n, k // BLOCK), "<f4")

        def chunks():
            for first in range(0, n, 128):
                packed, scale = pack_rows(fp32(rows[first:first + 128]))
                scales[first:first + len(packed)] = scale
                yield packed

        packed = self.external(base + "_Q4", [n, k // BLOCK, BLOCK // 2], T.UINT8, chunks())
        scale = self.external(base + "_scales", [scales.size], T.FLOAT, [scales])
        label = name.replace(".", "/") + "/MatMul"
        if self.linear:
            label = label.replace("attn/", "linear_attn/")
        return self.op("MatMulNBits", x, packed, scale, domain="com.microsoft", label=label,
                       K=k, N=n, bits=4, block_size=BLOCK, accuracy_level=1)

    def state(self, kind, dims, present_dims=None):
        suffix = str(self.layer) + "." + kind
        inp, out = "past_key_values." + suffix, "present." + suffix
        self.inputs.append(oh.make_tensor_value_info(inp, T.FLOAT, dims))
        self.outputs.append(oh.make_tensor_value_info(out, T.FLOAT, present_dims or dims))
        return inp, out

    def swish(self, x):
        return self.op("Mul", x, self.op("Sigmoid", x))

    def recurrent(self, x):
        c, h = self.c, self.hidden
        d, keys, heads = (c["linear_key_head_dim"], c["linear_num_key_heads"],
                          c["linear_num_value_heads"])
        kernel = c["linear_conv_kernel_dim"]
        key, value = keys * d, heads * d
        channels = 2 * key + value
        prefix = "layers.%d.linear_attn." % self.layer
        base = "model.layers.%d.attn." % self.layer
        qkv = self.weights(prefix + "in_proj_qkv.weight", (channels, h))
        q, k, v = (self.project(x, "attn." + n + "_proj", rows) for n, rows in
                   zip("qkv", (qkv[:key], qkv[key:2*key], qkv[2*key:])))
        z, a, b = (self.project(x, "attn." + n + "_proj",
                               self.weights(prefix + "in_proj_" + n + ".weight", (width, h)))
                   for n, width in (("z", value), ("a", heads), ("b", heads)))
        conv, next_conv = self.state("conv_state", [1, channels, kernel - 1])
        rec, next_rec = self.state("recurrent_state", [1, heads, d, d])
        filters = fp32(self.weights(prefix + "conv1d.weight", (channels, 1, kernel)))
        y = self.op("Transpose", self.op("Concat", q, k, v, axis=2), perm=[0, 2, 1])
        y = self.op("CausalConvWithState", y, self.tensor(base + "conv1d.weight", filters),
                    "", conv, domain="com.microsoft", ndim=1, activation="silu",
                    outputs=[base + "conv", next_conv])
        y = self.op("Transpose", y, perm=[0, 2, 1])
        q, k, v = [base + t for t in ("query", "key", "value")]
        self.op("Split", y, self.tensor(base + "sizes", np.array([key, key, value], "<i8")),
                label="linear_attn/split_qkv/Split", axis=2, outputs=[q, k, v])
        eps = self.tensor(base + "eps", np.float32(1e-6))
        axis = self.tensor(base + "axes", np.array([-1], "<i8"))

        def normalize(p):
            flat = self.reshape(p, [0, 0, -1, d])
            total = self.op("ReduceSum", self.op("Mul", flat, flat), axis, keepdims=1)
            unit = self.op("Div", flat, self.op("Sqrt", self.op("Add", total, eps)))
            return self.reshape(unit, [0, 0, -1])

        q = self.op("Mul", normalize(q), self.tensor(base + "scale", np.float32(d ** -.5)))
        bias = self.tensor(base + "dt_bias", fp32(self.weights(prefix + "dt_bias", (heads,))))
        decay = self.tensor(base + "neg_exp_A", -np.exp(fp32(self.weights(prefix + "A_log", (heads,)))))
        g = self.op("Mul", self.op("Softplus", self.op("Add", a, bias)), decay)
        y = self.op("LinearAttention", q, normalize(k), v, rec, g, self.op("Sigmoid", b),
                    domain="com.microsoft", q_num_heads=keys, kv_num_heads=heads,
                    update_rule="gated_delta", scale=1., outputs=[base + "attended", next_rec])
        norm = self.norm(self.reshape(y, [0, 0, -1, d]), prefix + "norm.weight", d, offset=0)
        y = self.op("Mul", self.reshape(norm, [0, 0, -1]), self.swish(z))
        return self.project(y, "attn.o_proj", self.weights(prefix + "out_proj.weight", (h, value)))

    def attention(self, x):
        c, h = self.c, self.hidden
        d, heads, groups = c["head_dim"], c["num_attention_heads"], c["num_key_value_heads"]
        prefix = "layers.%d.self_attn." % self.layer
        # q_proj interleaves each query head and its own output gate.
        pairs = self.weights(prefix + "q_proj.weight", (2 * heads * d, h)).reshape(heads, 2, d, h)
        q = self.project(x, "attn.q_proj", pairs[:, 0].reshape(heads * d, h))
        gate = self.project(x, "attn.z_proj", pairs[:, 1].reshape(heads * d, h))
        k, v = (self.project(x, "attn." + n + "_proj",
                             self.weights(prefix + n + "_proj.weight", (groups * d, h)))
                for n in "kv")

        def rotate(p, kind, count):
            p = self.norm(self.reshape(p, [0, 0, -1, d]), prefix + kind + "_norm.weight", d)
            return self.op("RotaryEmbedding", self.reshape(p, [0, 0, -1]), self.positions,
                           self.cos, self.sin, domain="com.microsoft", num_heads=count,
                           rotary_embedding_dim=self.rotary, interleaved=0, label="attn/" + kind + "_rope")

        q = rotate(q, "q", heads)
        k = rotate(k, "k", groups)
        past, present = zip(*(self.state(name, [1, groups, "past_sequence_length", d],
                                         [1, groups, "total_sequence_length", d])
                              for name in ("key", "value")))
        last = self.reshape(self.last_position, [1])
        y = self.op("GroupQueryAttention", q, k, v, *past, last, self.total,
                    domain="com.microsoft", num_heads=heads, kv_num_heads=groups,
                    do_rotary=0, rotary_interleaved=0, outputs=[prefix + "attended", *present])
        gated = self.op("Mul", y, self.op("Sigmoid", gate))
        return self.project(gated, "attn.o_proj", self.weights(prefix + "o_proj.weight", (h, heads*d)))

    def export(self):
        c, h = self.c, self.hidden
        layers = c["layer_types"]
        if (len(layers) != c["num_hidden_layers"] or
                set(layers) != {"linear_attention", "full_attention"} or
                c["linear_key_head_dim"] != c["linear_value_head_dim"] or
                c["linear_num_value_heads"] % c["linear_num_key_heads"] or
                c["num_attention_heads"] % c["num_key_value_heads"] or
                c["hidden_act"] != "silu" or not c["attn_output_gate"]):
            raise ValueError("incompatible hybrid text decoder")
        vocab = c["vocab_size"]
        embed = self.weights("embed_tokens.weight", (vocab, h))
        name = self.external("model.embed_tokens.weight", [vocab, h], T.FLOAT,
                             (fp32(embed[i:i+128]) for i in range(0, vocab, 128)))
        for key in ("input_ids", "attention_mask", "position_ids"):
            length = "total_sequence_length" if key == "attention_mask" else "sequence"
            self.inputs.append(oh.make_tensor_value_info(key, T.INT64, [1, length]))
        residual = self.info(self.op("Gather", name, "input_ids", label="embed_tokens/Gather",
                                     axis=0), self.width)
        self.positions = self.info(self.op("Identity", "position_ids", label="pos_ids/Identity"),
                                   [1, "sequence"], T.INT64)
        # Compute the last valid key index once at ingress. A split GQA
        # entry can then use index zero for its one-token warmup.
        mask = self.op("Cast", "attention_mask", label="attn_mask/Cast", to=T.INT32)
        length = self.op("ReduceSum", mask,
                         self.tensor("model.mask_axis", np.array([1], "<i8")),
                         label="attn_mask/ReduceSum", keepdims=1)
        self.last_position = self.info(self.op("Sub", length,
                                               self.tensor("model.one", np.int32(1)),
                                               label="attn_mask/last"), [1, 1], T.INT32)
        self.total = self.info(self.op("Cast", self.op("Size", "attention_mask"),
                                       label="attn_mask/length", to=T.INT32), [], T.INT32)
        rope = c["rope_parameters"]
        self.rotary = int(c["head_dim"] * rope["partial_rotary_factor"])
        # A large integer base promotes the frequency table to FP64 on NumPy 1.x.
        theta = np.float32(rope["rope_theta"])
        inv = theta ** (-np.arange(0, self.rotary, 2, dtype=np.float32) / self.rotary)
        phase = np.outer(np.arange(c["max_position_embeddings"], dtype=np.float32), inv)
        # Every full-attention entry references the same tables in the sidecar.
        self.cos = self.external("model.rotary_emb.cos_cache", phase.shape, T.FLOAT, [np.cos(phase)])
        self.sin = self.external("model.rotary_emb.sin_cache", phase.shape, T.FLOAT, [np.sin(phase)])
        ffn = c["intermediate_size"]
        for i, mode in enumerate(layers):
            self.layer, self.linear = i, mode == "linear_attention"
            self.prefix = "/model/layers.%d/" % i
            key = "layers.%d." % i
            if i:
                residual = self.info(self.op("Add", residual, down, label="input_layernorm/Add"),
                                     self.width)
            x = self.norm(residual, key + "input_layernorm.weight", h)
            y = self.info(self.recurrent(x) if self.linear else self.attention(x), self.width)
            residual = self.info(self.op("Add", residual, y, label="post_attention_layernorm/Add"),
                                 self.width)
            x = self.norm(residual, key + "post_attention_layernorm.weight", h)
            gate, up = (self.project(x, "mlp." + name,
                                     self.weights(key + "mlp." + name + ".weight", (ffn, h)))
                        for name in ("gate_proj", "up_proj"))
            down = self.info(self.project(self.op("Mul", self.swish(gate), up), "mlp.down_proj",
                                          self.weights(key + "mlp.down_proj.weight", (h, ffn))),
                             self.width)
        self.layer, self.linear = len(layers), False
        self.prefix = "/model/layers.%d/" % self.layer
        y = self.norm(self.op("Add", residual, down, label="final_norm_layernorm/Add"),
                      "norm.weight", h)
        self.prefix = "/"
        logits = self.project(y, "lm_head", self.weights("lm_head.weight", (vocab, h)))
        self.op("Identity", logits, label="lm_head/Identity", outputs=["logits"])
        self.outputs.insert(0, oh.make_tensor_value_info("logits", T.FLOAT, [1, "sequence", vocab]))
        graph = oh.make_graph(self.nodes, "hybrid-decoder", self.inputs, self.outputs,
                              self.initializers, value_info=self.values)
        return oh.make_model(graph, ir_version=10, opset_imports=[
            oh.make_opsetid("", 21), oh.make_opsetid("com.microsoft", 1)])



def freeze_profiles(args):
    """Bind a verified export to the installed C++ planner and deployment owner."""
    import os
    import re
    import shutil
    import subprocess
    from model_assets import read_json, sealed_manifest, verify_file
    from qwen_catalog_layout import declared_qwen_layout_roles, planning_graph_digest

    def write(path, obj):
        with path.open("x") as f:
            json.dump(obj, f, sort_keys=True, separators=(",", ":"))

    def record(path):
        return dict(path=path.name, bytes=path.stat().st_size, sha256=sha256(path))

    def digest(value):
        data = json.dumps(value, sort_keys=True, separators=(",", ":")).encode()
        return "sha256:" + hashlib.sha256(data).hexdigest()

    root = args.output.resolve()
    export = args.profiles.resolve()
    receipt = read_json(export / "recipe.json")
    config = receipt["text_config"]
    toy = receipt["toy"]
    layers = config["num_hidden_layers"]
    if not toy and not (args.tokenizer and args.tokens and args.repository and args.revision):
        raise ValueError("supply the checkpoint tokenizer, prompt IDs, repository and revision")
    prompt = args.tokens or [5, 6, 7]
    if (not 0 < args.new_tokens or len(prompt) + args.new_tokens > config["max_position_embeddings"]
            or any(not 0 <= i < config["vocab_size"] for i in prompt)):
        raise ValueError("invalid token range or context length")
    resources = args.prefix / "share/ndnsf/Experiments"
    inspector = args.prefix / "libexec/ndnsf-tests/native-source-inspect"
    requester = args.prefix / "bin/DI_NativeRequester"
    base = read_json(resources / "profiles/qwen06b-tp-cpu.json")
    fixtures = resources / "fixtures/native-deployment"
    catalog = read_json(fixtures / "qwen06b-full-catalog.json")
    options = read_json(fixtures / "qwen06b-generation-options.json")
    root.mkdir(mode=0o700, parents=True)
    graph, weights = root / "model.onnx", root / "model.onnx.data"
    for dest in (graph, weights):
        row = receipt["files"][dest.name]
        src = verify_file(export, dict(path=dest.name, **row))
        os.link(src, dest)
    tokenizer = root / "tokenizer.json"
    if toy:
        # One distinct printable token per ID, including generated IDs.
        write(tokenizer, dict(version="1.0", model=dict(type="WordLevel", unk_token="t0",
              vocab={"t%d" % i: i for i in range(config["vocab_size"])})))
    else:
        shutil.copyfile(args.tokenizer, tokenizer)
    repository = args.repository or "Toy/Qwen-Hybrid"
    revision = args.revision or sha256(export / "recipe.json")
    recipe = dict(assetId="qwen-hybrid-" + revision[:12], recipeVersion=1,
                  repository=repository, revision=revision, license="synthetic" if toy else "upstream",
                  toolVersions={k: receipt[k] for k in ("exporter", "onnx", "numpy")},
                  transforms=[dict(kind="MatMulNBits", bits=4, blockSize=128, zeroPoint=8)],
                  modelContract=config, files=dict(canonicalGraph=record(graph),
                  canonicalWeights=record(weights), tokenizer=record(tokenizer)))
    write(root / "assets.json", recipe)
    write(root / "asset-manifest.json", sealed_manifest(recipe))
    size = graph.stat().st_size + weights.stat().st_size
    model = catalog["model"]
    model.update(model_name=repository, source_revision=revision,
                 content_digest=digest(recipe["files"]), semantics_digest=digest(config),
                 graph_digest=planning_graph_digest(repository, revision, "float32", [[0, layers]]))
    mapping = {"embedding": [], "final-norm-head": []}
    graph_proto = onnx.load(str(graph), load_external_data=False).graph
    for i, node in enumerate(graph_proto.node):
        match = re.match(r"/model/layers\.(\d+)/", node.name)
        if match and int(match[1]) < layers:
            group = "layer-%02d" % int(match[1])
        elif match or node.name.startswith("/lm_head/"):
            group = "final-norm-head"
        else:
            group = "embedding"
        mapping.setdefault(group, []).append(i)
    catalog["node_mapping"] = mapping
    role = catalog["splitter"]["roles"][0]
    mib = 1 << 20
    budget = size + 16 * mib
    # The assembler retains authenticated material while the protobuf and its
    # serialized copy coexist. Small sidecar tensors are inlined, so even an
    # external-data export can require three copies of those bytes.
    external_sizes = (int(item.value) for t in graph_proto.initializer
                      for item in t.external_data if item.key == "length")
    inline = sum(length for length in external_sizes if length <= mib)
    assembled = max(2 * budget, budget + 2 * (graph.stat().st_size + inline))
    catalog["recipe"].update(max_assembled_bytes=assembled, max_source_bytes=budget,
                             artifact_profile_digest=digest([receipt["exporter"], model["content_digest"]]))
    split = catalog["splitter"]
    # FP32 state for one sequence, including fixed recurrent and convolution state.
    linear = config["layer_types"].count("linear_attention")
    keys = config["linear_num_key_heads"] * config["linear_key_head_dim"]
    values = config["linear_num_value_heads"] * config["linear_value_head_dim"]
    history = (2 * keys + values) * (config["linear_conv_kernel_dim"] - 1)
    recurrent = values * config["linear_key_head_dim"]
    kv = 2 * config["num_key_value_heads"] * config["head_dim"] * (len(prompt) + args.new_tokens)
    state_bytes = 4 * (linear * (history + recurrent) + (layers - linear) * kv)
    split["resources_by_role"][role].update(weight_bytes=budget, kv_bytes=state_bytes)
    split.update(layer_ranges=[[0, layers]], weight_bytes_by_role={role: budget},
                 artifact_digests_by_role={role: digest([model["content_digest"], layers])})
    inputs, outputs = {}, {}
    for i, kind in enumerate(config["layer_types"]):
        names = ("conv_state", "recurrent_state") if kind == "linear_attention" else ("key", "value")
        # The adapter's two semantic slots bind to the concrete ONNX names.
        for slot, name in zip(("key", "value"), names):
            inputs["past_%s.%d" % (slot, i)] = ["past_key_values.%d.%s" % (i, name)]
            outputs["present_%s.%d" % (slot, i)] = ["present.%d.%s" % (i, name)]
    catalog["state_inputs"], catalog["state_outputs"] = {role: inputs}, {role: outputs}
    ins, outs = ([v[0] for v in table.values()] for table in (inputs, outputs))
    options.update(outputMode="FULL", stateInputNames=ins, stateOutputNames=outs,
                   maxNewTokens=args.new_tokens, eosTokenIds=[255] if toy else receipt["eosTokenIds"],
                   stateSuccessorMap=",".join(x + "=" + y for x, y in zip(ins, outs)))
    write(root / "generation.json", options)
    write(root / "base.json", catalog)
    native = json.loads(subprocess.check_output(
        [inspector, "--planning", root / "base.json", graph, weights,
         "sha256:" + recipe["files"]["canonicalWeights"]["sha256"]], timeout=600))
    if native["initializer_object_digest"] != "sha256:" + recipe["files"]["canonicalWeights"]["sha256"]:
        raise ValueError("native issuer disagrees with the exported weights")
    topology = root / "topology.conf"
    shutil.copyfile(Path(__file__).resolve().parent / "Topology/qwen-cpu-star.conf", topology)
    budgets = base["budgets"]
    # ModelPreparationCache reserves two source bounds plus the assembly
    # bound. ProviderArtifactCache charges one source, one assembly and 64 KiB.
    # Leave headroom for tokenizer, catalog and parser overhead.
    budgets.update(maxPreparedBytes=2 * budget + assembled + 512 * mib,
                   storageBytes=8 * budget + 8192 * mib,
                   artifactCacheMaxMiB=(budget + assembled + mib - 1) // mib + 512)
    if toy:
        budgets.update(requestTimeoutMs=90000, noProgressMs=45000, permissionWaitMs=45000)
    roles = ["requester"] + ["provider%d" % i for i in range(4)] + ["router"]
    for label, degrees in [("single", [1]), ("pp2", [1, 1]), ("pp4", [1, 1, 1, 1]),
                           ("tp2", [2]), ("tp3", [3]), ("tp4", [4])]:
        # The native planner assigns at least one complete layer to each stage.
        if len(degrees) > layers:
            continue
        spec = dict(catalog=catalog, layouts=[dict(tensor_degrees=degrees)], max_candidates=1)
        write(root / (label + "-layout.json"), spec)
        derived = json.loads(subprocess.check_output(
            [requester, "--derive-qwen-layouts", root / (label + "-layout.json")], timeout=30))
        path = root / (label + "-catalog.json")
        write(path, derived)
        units = declared_qwen_layout_roles(derived["splitter"], single=True)
        providers = []
        for i, unit in enumerate(units):
            name = "provider%d" % i
            resources_row = {"cpus": 4, "onnx-cpu-threads": 4, "limit-memory-mib": args.memory_mib,
                             "limit-nic-mbps": 1000, "limit-disk-mib": args.disk_mib,
                             "disk-media": "ssd", "nic-interface": name + "-eth0"}
            if not toy or args.qualification:
                resources_row["exact-packet-disk-mib"] = 1024
                resources_row["admission-lease-ttl-ms"] = budgets["requestTimeoutMs"]
            providers.append(dict(node=name, roles=[unit], resources=resources_row))
        profile = dict(schema="ndnsf-experiment-local-profile-v1", id="qwen-" + label,
                       assetRecipe=record(root / "assets.json"), catalog=record(path),
                       generationOptions=record(root / "generation.json"),
                       model=dict(name="/Model/" + repository, family="qwen", repository=repository,
                                  revision=revision, precision="float32", quantization="weight_only_int4"),
                       requestIdentities=base["requestIdentities"], budgets=budgets,
                       requireResourceEvidence=True,
                       canonicalGraphIdentity=native["canonical_graph_digest"],
                       platform=dict(kind="minindn", default_node="requester", topology=record(topology)),
                       nodes=[dict(id=n, host=n, cpus=4, gpu_devices=[]) for n in roles],
                       fixture=dict(turns=[dict(input_tokens=prompt)] * 4), providers=providers)
        if args.qualification:
            profile["fixture"]["turns"] = profile["fixture"]["turns"][:1]
            profile["providerCapture"] = {
                "provider-%d" % i: {"sample-kv-state-values": True,
                                    "capture-complete-kv-state": False,
                                    "capture-logits-output": ["logits"]}
                for i in range(len(providers))}
        write(root / (label + ".json"), profile)
        if toy and not args.qualification and label == "tp2":
            profile["placementMode"] = "dynamic"
            for provider in providers:
                del provider["roles"]
            write(root / (label + "-dynamic.json"), profile)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--checkpoint", type=Path)
    inputs.add_argument("--toy", action="store_true")
    parser.add_argument("--output", required=True, type=Path)
    inputs.add_argument("--profiles", type=Path, help="verified export for the MiniNDN matrix")
    parser.add_argument("--prefix", type=Path, default=Path("/usr/local"))
    parser.add_argument("--memory-mib", type=int, default=8192)
    parser.add_argument("--disk-mib", type=int, default=8192)
    parser.add_argument("--qualification", action="store_true",
                        help="one independent request with sparse state and logit checks")
    parser.add_argument("--new-tokens", type=int, default=4)
    parser.add_argument("--tokens", type=int, nargs="+")
    parser.add_argument("--repository")
    parser.add_argument("--revision")
    parser.add_argument("--tokenizer", type=Path)
    args = parser.parse_args()
    if args.profiles:
        return freeze_profiles(args)
    if args.qualification:
        parser.error("--qualification requires --profiles")
    root = args.checkpoint.resolve() if args.checkpoint else None
    config = TOY if args.toy else json.loads((root / "config.json").read_text())["text_config"]
    end = [255] if args.toy else json.loads((root / "generation_config.json").read_text())["eos_token_id"]
    if isinstance(end, int):
        end = [end]
    if (not isinstance(end, list) or not end or
            any(type(i) is not int or not 0 <= i < config["vocab_size"] for i in end) or
            len(set(end)) != len(end)):
        raise ValueError("invalid generation EOS ids")
    args.output.mkdir(parents=True, exist_ok=False)
    weights = Weights(root)
    graph_path = args.output / "model.onnx"
    data_path = args.output / "model.onnx.data"
    with data_path.open("xb") as data:
        model = Decoder(config, weights, data).export()
    graph_path.write_bytes(model.SerializeToString())
    recipe = dict(blockSize=BLOCK, bits=4, zeroPoint=8, dtype="float32", toy=args.toy,
                  text_config=config, eosTokenIds=end, exporter=sha256(Path(__file__)), onnx=onnx.__version__,
                  numpy=np.__version__, weights={p.name: sha256(p) for p in weights.headers},
                  files={p.name: dict(sha256=sha256(p), bytes=p.stat().st_size)
                         for p in (graph_path, data_path)})
    (args.output / "recipe.json").write_text(json.dumps(recipe, sort_keys=True, indent=2) + "\n")


if __name__ == "__main__":
    main()
