#!/usr/bin/env python3
"""Prepare a one-layer Qwen4 generation graph with two physical expert branches."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import sys
import tempfile

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper


HIDDEN = 64
STREAMS = 4
VOCABULARY = 256
DOMAIN = "ndnsf.qwen4"
FIXTURES = Path(__file__).resolve().parent
EXPERIMENTS = FIXTURES.parents[2] / "Experiments"


def make_graph(trunk_path, expert_path, *, use_qsa=False, use_ple=False):
    trunk = onnx.load(trunk_path).graph
    experts = onnx.load(expert_path).graph
    weights = {tensor.name: tensor for tensor in trunk.initializer}
    expert_weights = {tensor.name: tensor for tensor in experts.initializer}
    tensors = {}
    inputs, outputs, ports, nodes = [], [], [], []

    def port(boundary, name, shape, dtype=TensorProto.FLOAT):
        boundary.append(helper.make_tensor_value_info(name, dtype, shape))

    def array(name, values):
        tensors[name] = numpy_helper.from_array(np.asarray(values), name)
        return name

    rng = np.random.default_rng(275)
    embedding = rng.uniform(-0.2, 0.2, (VOCABULARY, HIDDEN)).astype(np.float32)
    array("embedding", embedding)
    array("unsqueeze", np.array([1], dtype=np.int64))
    array("repeat_streams", np.array([1, STREAMS, 1], dtype=np.int64))
    port(inputs, "input_ids", [1, "seq"], TensorProto.INT64)
    array("batch_axis", np.array([0], dtype=np.int64))
    nodes.extend([
        helper.make_node("Squeeze", ["input_ids", "batch_axis"], ["tokens"]),
        helper.make_node("Gather", ["embedding", "tokens"], ["hidden"]),
        helper.make_node("Unsqueeze", ["hidden", "unsqueeze"], ["hidden_one_stream"]),
        helper.make_node("Tile", ["hidden_one_stream", "repeat_streams"], ["hcut"]),
    ])
    port(ports, "hcut", ["seq", STREAMS, HIDDEN])
    if use_ple:
        port(ports, "tokens", ["seq"], TensorProto.INT64)
    for name in ("hcfg", "ecfg"):
        config = numpy_helper.to_array(weights[name]).copy()
        config[1] = 0
        array(name, config)

    router = np.zeros((256, HIDDEN), dtype=np.float32)
    for begin in (0, 128):
        router[begin:begin + 8, 0] = [-4, -3, -2, -1, 1, 2, 3, 4]
    array("router", router)
    shared_config = array("shared_config", np.array([5, 0, HIDDEN, 16], dtype=np.int64))

    layer = "l3" if use_qsa else "l0"
    trunk_input = "l2_out" if use_qsa else "h0"
    trunk_ops = [node for node in trunk.node
                 if any(name.startswith(layer + "_") for name in node.output)][:4]
    if use_qsa:
        qsa_rng = np.random.default_rng(3275)
        qsa_weights = array("indexer_weights",
            qsa_rng.uniform(-0.05, 0.05, (16, HIDDEN)).astype(np.float32))
        qsa_norm = array("indexer_norm", np.zeros(8, dtype=np.float32))
        project_config = array("indexer_project", np.array([5, HIDDEN, 1, 1, 8], np.int64))
        mask_config = array("indexer_mask", np.array([1, 8, 0, 2, 1], np.int64))
        positions = np.arange(32, dtype=np.float32)
        cos_table = array("rope_cos", np.repeat(np.cos(positions)[:, None], 2, axis=1))
        sin_table = array("rope_sin", np.repeat(np.sin(positions)[:, None], 2, axis=1))
        zero = array("zero", np.array(0, dtype=np.int64))
        one = array("one", np.array(1, dtype=np.int64))
    if use_ple:
        ple_rng = np.random.default_rng(4275)
        channels = STREAMS * HIDDEN
        table = ple_rng.uniform(-0.1, 0.1, (1024, 8)).astype(np.float32)
        table_bits = (table.view(np.uint32) >> 16).astype("<u2")
        table_tensor = onnx.TensorProto(name="ple_table", data_type=TensorProto.BFLOAT16,
                                      dims=table.shape, raw_data=table_bits.tobytes())
        tensors[table_tensor.name] = table_tensor
        ple_key = array("ple_key",
                        ple_rng.uniform(-0.05, 0.05, (channels, 128)).astype(np.float32))
        ple_value = array("ple_value",
                          ple_rng.uniform(-0.05, 0.05, (HIDDEN, 128)).astype(np.float32))
        ple_norm = array("ple_norm", np.zeros(channels, dtype=np.float32))
        ple_conv = array("ple_conv",
                         np.tile(np.array([0.125, -0.25, 0.5, 0.25], dtype=np.float32),
                                 (channels, 1)))
        ple_config = array("ple_config", np.array([0, STREAMS, HIDDEN], np.int64))
        ngram_config = array("ple_ngram", np.array([256, 255, 17, 3, 8, 0, 1234, 0], np.int64))
        history_start = array("ple_history_start", np.array([-2], np.int64))
        history_end = array("ple_history_end", np.array([np.iinfo(np.int64).max], np.int64))

    def add_ple_nodes(rank):
        def local(tag):
            return f"ple.{tag}.r{rank}"

        past = local("recent")
        conv_state = local("conv")
        port(inputs, past, [2], TensorProto.INT64)
        port(inputs, conv_state, [channels * 9])
        port(outputs, past + ".next", [2], TensorProto.INT64)
        port(outputs, conv_state + ".next", [channels * 9])
        nodes.extend([
            helper.make_node("PleNgramContext", ["tokens", past, ngram_config], [local("ids")],
                             domain=DOMAIN),
            helper.make_node("PleLayer", ["hcut", local("ids"), table_tensor.name, ple_key, ple_value,
                ple_norm, ple_norm, ple_norm, ple_conv, conv_state, ple_config],
                [local("output"), conv_state + ".next"], domain=DOMAIN),
            helper.make_node("Add", ["hcut", local("output")], [local("hidden")]),
            helper.make_node("Concat", [past, "tokens"], [local("history")], axis=0),
            helper.make_node("Slice", [local("history"), history_start, history_end],
                             [past + ".next"]),
        ])
        return local("hidden")

    def add_qsa_nodes(rank, replacements):
        def local(tag):
            return f"qsa.{tag}.r{rank}"

        hidden = replacements[layer + "_a_mixed"]
        raw_past, raw_next = local("raw_past"), local("raw_next")
        port(inputs, raw_past, ["past", 8])
        port(outputs, raw_next, ["total", 8])
        nodes.extend([
            helper.make_node("Shape", [raw_past], [local("past_shape")]),
            helper.make_node("Shape", [hidden], [local("new_shape")]),
            helper.make_node("Gather", [local("past_shape"), zero], [local("old_count")]),
            helper.make_node("Gather", [local("new_shape"), zero], [local("new_count")]),
            helper.make_node("Add", [local("old_count"), local("new_count")], [local("total")]),
            helper.make_node("Range", [zero, local("total"), one], [local("all_positions")]),
            helper.make_node("Range", [local("old_count"), local("total"), one],
                             [local("new_positions")]),
            helper.make_node("Gather", [cos_table, local("all_positions")], [local("all_cos")]),
            helper.make_node("Gather", [sin_table, local("all_positions")], [local("all_sin")]),
            helper.make_node("Gather", [cos_table, local("new_positions")], [local("new_cos")]),
            helper.make_node("Gather", [sin_table, local("new_positions")], [local("new_sin")]),
            helper.make_node("QsaProject", [hidden, qsa_weights, qsa_norm, qsa_norm,
                local("new_cos"), local("new_sin"), project_config], [local("query"), local("raw_new")],
                domain=DOMAIN),
            helper.make_node("Concat", [raw_past, local("raw_new")], [raw_next], axis=0),
            helper.make_node("QsaSelectRopeMask", [local("query"), raw_next, qsa_norm,
                local("all_cos"), local("all_sin"), mask_config], [local("mask")], domain=DOMAIN),
        ])
        replacements.update({layer + "_acos": local("new_cos"), layer + "_asin": local("new_sin"),
                             layer + "_sel": local("mask")})

    for rank in range(2):
        suffix = str(rank)
        replacements = {trunk_input: add_ple_nodes(rank) if use_ple else "hcut"}
        states = [(layer + "_ck", ["past", 8], ["total", 8]),
                  (layer + "_cv", ["past", 8], ["total", 8])] if use_qsa else [
                  ("l0_gcs", [192], [192]), ("l0_grs", [128], [128])]
        for name, previous_shape, next_shape in states:
            replacements[name] = f"{name}.r{rank}"
            replacements[name + "2"] = f"{name}.r{rank}.next"
            port(inputs, replacements[name], previous_shape)
            port(outputs, replacements[name + "2"], next_shape)

        for base in trunk_ops:
            if base.op_type == "Attention":
                add_qsa_nodes(rank, replacements)
            bound = []
            for name in base.input:
                if name in replacements:
                    bound.append(replacements[name])
                elif name in weights:
                    tensors.setdefault(name, weights[name])
                    bound.append(name)
                else:
                    raise ValueError(f"unexpected {layer} trunk input {name}")
            renamed_outputs = []
            for name in base.output:
                replacements.setdefault(name, f"{name}.r{rank}")
                renamed_outputs.append(replacements[name])
            nodes.append(helper.make_node(base.op_type, bound, renamed_outputs, domain=DOMAIN))

        for name in ("gate" + suffix, "down" + suffix):
            tensors[name] = expert_weights[name]
        config = numpy_helper.to_array(expert_weights["cfg" + suffix]).copy()
        config[1] = 0
        config[5] = 8
        array("cfg" + suffix, config)
        partial = "partial" + suffix
        port(ports, partial, ["seq", HIDDEN])
        nodes.append(helper.make_node("MoeExpertPartialBf16Local",
            [replacements[layer + "_m_mixed"], "router", "gate" + suffix,
             "down" + suffix, "cfg" + suffix], [partial], domain=DOMAIN))
        if rank == 0:
            shared_weights = [layer + weight for weight in ("_msg", "_msu", "_msd", "_mg")]
            for name in shared_weights:
                tensors[name] = weights[name]
            nodes.append(helper.make_node("MoeShared", [replacements[layer + "_m_mixed"],
                *shared_weights, shared_config], ["shared0"], domain=DOMAIN))
            for name, shape in ((layer + "_h1", ["seq", STREAMS, HIDDEN]),
                                (layer + "_m_injout", ["seq", STREAMS])):
                port(ports, replacements[name], shape)
            port(ports, "shared0", ["seq", HIDDEN])

    for rank in range(2):
        merged = "routed" + str(rank)
        nodes.append(helper.make_node("Add", ["partial0", "partial1"], [merged]))
        port(ports, merged, ["seq", HIDDEN])

    array("stream_axis", np.array([1], dtype=np.int64))
    array("head", rng.uniform(-0.15, 0.15, (HIDDEN, VOCABULARY)).astype(np.float32))
    nodes.extend([
        helper.make_node("Add", ["routed0", "shared0"], ["moe0"]),
        helper.make_node("HcExpand", [layer + "_h1.r0", "moe0", layer + "_m_injout.r0", "ecfg"],
                         ["post_hc"], domain=DOMAIN),
        helper.make_node("ReduceMean", ["post_hc", "stream_axis"], ["head_input"], keepdims=0),
        helper.make_node("MatMul", ["head_input", "head"], ["logits"]),
    ])
    port(outputs, "logits", ["seq", VOCABULARY])
    name = "PLE" if use_ple else "QSA" if use_qsa else "GDN"
    graph = helper.make_graph(nodes, f"Qwen4 {name} EP2 generation fixture",
                             inputs, outputs, list(tensors.values()), value_info=ports)
    model = helper.make_model(graph, ir_version=8, opset_imports=[
        helper.make_opsetid("", 18), helper.make_opsetid(DOMAIN, 1)])
    onnx.checker.check_model(model)
    return model


def write_deployment_inputs(model, output, *, layer, layer_count=1, catalog_path=None,
                            capture_outputs=(), source_directory=None):
    # The host prepares files. The native catalog checks every declared role and port.
    sys.path.insert(0, str(EXPERIMENTS))
    from model_assets import file_digest, sealed_manifest

    output.mkdir(mode=0o700)

    def row(name):
        path = output / name
        return dict(path=name, bytes=path.stat().st_size, sha256=file_digest(path))

    def write(name, data):
        (output / name).write_text(json.dumps(data, indent=2) + "\n")
        return row(name)

    catalog_path = catalog_path or FIXTURES / f"qwen4-{layer}-ep2-catalog.json"
    catalog = json.loads(catalog_path.read_text())
    graph_file = catalog["source"]["file"]
    if Path(graph_file).name != graph_file:
        raise ValueError("toy catalog graph must have a relative filename")
    external_file = catalog["source"].get("initializer_file")
    if external_file and Path(external_file).name != external_file:
        raise ValueError("toy catalog initializer must have a relative filename")
    if source_directory is not None:
        if model is not None or external_file is None:
            raise ValueError("compiled fixture requires a graph and sidecar directory")
        for filename in (graph_file, external_file):
            shutil.copyfile(source_directory / filename, output / filename)
    elif external_file:
        onnx.save_model(model, output / graph_file, save_as_external_data=True,
                        all_tensors_to_one_file=True, location=external_file, size_threshold=1024)
    else:
        onnx.save_model(model, output / graph_file)
        with tempfile.TemporaryDirectory(dir=output) as directory:
            external = Path(directory) / "graph.onnx"
            onnx.save_model(model, external, save_as_external_data=True,
                            all_tensors_to_one_file=True, location="weights.data", size_threshold=0)
            (external.parent / "weights.data").rename(output / "weights.data")
    graph = row(graph_file)
    if catalog["source"]["digest"] != "sha256:" + graph["sha256"]:
        raise ValueError("generated graph differs from the source sealed in the toy catalog")
    weight_row = row(external_file or "weights.data")
    if external_file and catalog["source"]["initializer_digest"] != "sha256:" + weight_row["sha256"]:
        raise ValueError("generated initializer file differs from the sealed toy catalog")

    vocab = dict([("[UNK]", 0)] + [(f"token-{index}", index) for index in range(1, VOCABULARY)])
    tokenizer = write("tokenizer.json", {
        "version": "1.0", "truncation": None, "padding": None, "added_tokens": [],
        "normalizer": None, "pre_tokenizer": {"type": "Whitespace"},
        "post_processor": None, "decoder": None,
        "model": {"type": "WordLevel", "vocab": vocab, "unk_token": "[UNK]"},
    })
    descriptor = catalog["model"]
    name, revision = descriptor["model_name"], descriptor["source_revision"]
    generator = "prepare-qwen4-onnx-graph.py" if source_directory is not None else "generate-qwen4-gdn-ep2.py"
    recipe = dict(assetId=name, recipeVersion=2, repository="spec275/local-toy", revision=revision,
        license=dict(identifier="test-only", repository="spec275/local-toy", revision=revision,
                     fileRole="tokenizer"),
        toolVersions=dict(onnx=onnx.__version__, onnxruntime="1.26.0"),
        transforms=[dict(tool=generator, step=graph["path"], sha256=graph["sha256"])],
        modelContract=dict(layers=layer_count, hiddenSize=HIDDEN, vocabularySize=VOCABULARY, eosTokenIds=[255],
                           maxContextTokens=32, inputIds="input_ids", outputs="logits"),
        files=dict(canonicalGraph=graph, canonicalWeights=weight_row, tokenizer=tokenizer))
    recipe_ref = write("asset-recipe.json", recipe)
    write("asset-manifest.json", sealed_manifest(recipe))

    plan = catalog["splitter"]["step_template_v2"]
    roles = [role for stage in plan["stage_layout"] for role in stage["unit_role_ids"]]
    pairs = [(catalog["state_inputs"][role][key][0], catalog["state_outputs"][role][key][0])
             for role in roles for key in sorted(catalog["state_inputs"][role])]
    options = write("generation-options.json", dict(tokenInputName="input_ids", eosTokenIds=[255],
        maxNewTokens=3, outputMode="TOKEN_STREAMING", useCache=True,
        sampling=dict(mode="Greedy", topK=1, topP=1.0, temperature=0.0, repetitionPenalty=1.0,
                      seed=275), stateInputNames=[pair[0] for pair in pairs],
        stateOutputNames=[pair[1] for pair in pairs],
        stateSuccessorMap=",".join(f"{key}={value}" for key, value in pairs), stopStrings=[]))
    shutil.copyfile(EXPERIMENTS / "Topology/spec270-wired-star.conf", output / "topology.conf")
    topology_nodes = ["router", "requester", "provider0", "provider1"]
    bounds = catalog["recipe"]
    preparation_budget = max(128 << 20,
                             2 * bounds["max_source_bytes"] + bounds["max_assembled_bytes"] +
                             (16 << 20))
    profile = dict(schema="ndnsf-experiment-local-profile-v1", id=name,
        assetRecipe=recipe_ref, catalog=write("catalog.json", catalog), generationOptions=options,
        model=dict(name=name, repository=name, revision=revision, family="qwen", precision="float32",
                   quantization="none"),
        budgets=dict(maxPreparedBytes=preparation_budget, conversationRetentionMs=300000,
                     requestTimeoutMs=90000, permissionWaitMs=15000, noProgressMs=15000,
                     publicationMarginBytes=1 << 20, storageBytes=256 << 20, bootstrapMs=30000,
                     largeDataImsLimit=64, journalBytes=8 << 20),
        canonicalGraphIdentity=catalog["source"]["canonical_graph_digest"],
        requestIdentities={field: "sha256:" + hashlib.sha256((name + "/" + field).encode()).hexdigest()
                           for field in ("taskDescriptor", "adapterComposition", "inputLayout")},
        platform=dict(kind="minindn", topology=row("topology.conf"), default_node="router",
                      actor_nodes={"requester": "requester"}),
        providers=[dict(roles=[role], node=f"provider{index}") for index, role in enumerate(roles)],
        nodes=[dict(id=node, host=node, cpus=2) for node in topology_nodes],
        plannerKind="native-qwen4-expert" if plan["tensor_degree"] == 2 else "native-qwen4-pipeline",
        fixture=dict(tensor_name="input_ids", turns=[dict(input_tokens=[5, 7]),
                                                     dict(input_tokens=[8, 9])],
                     expected_committed_prefix=[5, 10]))
    if capture_outputs:
        if len(capture_outputs) != len(roles):
            raise ValueError("capture must declare the outputs of each Provider")
        profile["providerCapture"] = {
            f"provider-{index}": {"capture-complete-kv-state": True,
                                  "capture-logits-output": names}
            for index, names in enumerate(capture_outputs)
        }
    write("profile.json", profile)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--deployment", action="store_true", help="write local deployment inputs")
    layers = parser.add_mutually_exclusive_group()
    layers.add_argument("--qsa-layer", action="store_true", help="generate the indexed attention graph")
    layers.add_argument("--ple-layer", action="store_true", help="generate the PLE and GDN graph")
    args = parser.parse_args()
    model = make_graph(FIXTURES / "qwen4-toy4-stateful.onnx", FIXTURES / "qwen4-ep2-40.onnx",
                       use_qsa=args.qsa_layer, use_ple=args.ple_layer)
    if args.deployment:
        layer = "qsa" if args.qsa_layer else "ple" if args.ple_layer else "gdn"
        write_deployment_inputs(model, args.output, layer=layer)
    else:
        onnx.save_model(model, args.output)


if __name__ == "__main__":
    main()
