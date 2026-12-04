#!/usr/bin/env python3
"""Compose Qwen4 layers for CPU FULL, PP2, and EP2 toy runs."""
import argparse
import importlib.util
import json
from pathlib import Path

import onnx
from onnx import TensorProto, helper, numpy_helper


FIXTURES = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("qwen4_toy_layer",
                                              FIXTURES / "generate-qwen4-gdn-ep2.py")
layers = importlib.util.module_from_spec(spec)
spec.loader.exec_module(layers)


def compose(layer_count, mode):
    trunk = FIXTURES / "qwen4-toy4-stateful.onnx"
    expert = FIXTURES / "qwen4-ep2-40.onnx"
    prototypes = {
        "gdn": layers.make_graph(trunk, expert).graph,
        "ple": layers.make_graph(trunk, expert, use_ple=True).graph,
        "qsa": layers.make_graph(trunk, expert, use_qsa=True).graph,
    }
    sources = {kind: {value.name: value for value in graph.initializer}
               for kind, graph in prototypes.items()}
    baseline = prototypes["gdn"]
    initializers, intermediates = {}, {}
    inputs, outputs, nodes, groups = [baseline.input[0]], [], [], []
    ep = mode == "ep2"
    cut = 20
    state_pairs = [{}, {}] if mode != "full" else [{}]
    cut_node = None

    def tensor_info(value, name):
        copied = onnx.ValueInfoProto()
        copied.CopyFrom(value)
        copied.name = name
        return copied

    def port(name, shape, dtype=TensorProto.FLOAT):
        intermediates[name] = helper.make_tensor_value_info(name, dtype, shape)

    def group(identifier, rank, first, layer, state=()):
        groups.append(dict(id=identifier, rank=rank, layer=layer, state=list(state),
                           nodes=list(range(first, len(nodes)))))

    def weight(kind, name):
        identity = f"weights.{kind}.{name}"
        if identity not in initializers:
            value = onnx.TensorProto()
            value.CopyFrom(sources[kind][name])
            value.name = identity
            initializers[identity] = value
        return identity

    def copy_nodes(kind, source_nodes, mapped):
        for source in source_nodes:
            node = onnx.NodeProto()
            node.CopyFrom(source)
            del node.input[:]
            node.input.extend(weight(kind, name) if name in sources[kind] else mapped(name)
                              for name in source.input)
            del node.output[:]
            node.output.extend(mapped(name) for name in source.output)
            nodes.append(node)

    copy_nodes("gdn", baseline.node[:4], lambda name: name)
    port("tokens", ["seq"], TensorProto.INT64)
    port("hcut", ["seq", layers.STREAMS, layers.HIDDEN])
    group("ingress", 0, 0, 0)
    if not ep:
        nodes.append(helper.make_node("Identity", ["tokens"], ["ple_input_ids"]))
        port("ple_input_ids", ["seq"], TensorProto.INT64)
    frontier = ["hcut", "hcut"]
    for index in range(layer_count):
        kind = "ple" if index == 1 else "qsa" if index % 4 == 3 else "gdn"
        source = prototypes[kind]
        layer = "l3" if kind == "qsa" else "l0"
        prefix = f"layer{index}."
        final = index + 1 == layer_count
        rank0_end = next(i + 1 for i, node in enumerate(source.node) if "shared0" in node.output)
        rank1_end = next(i + 1 for i, node in enumerate(source.node) if "partial1" in node.output)
        rotor = numpy_helper.to_array(sources[kind]["router"]).copy()
        rotor *= 1 + index / layer_count
        router = numpy_helper.from_array(rotor, prefix + "router")
        initializers[router.name] = router

        def named(name):
            return prefix + name

        if not ep and index == 3:
            zero, one = weight("qsa", "zero"), weight("qsa", "one")
            for name, array in (("position_axis", [0]), ("position_rows", [4, 1])):
                initializers[name] = helper.make_tensor(name, TensorProto.INT64, [len(array)], array)
            nodes.extend([
                helper.make_node("Shape", ["layer3.qsa.raw_past.r0"], ["prefix_shape"]),
                helper.make_node("Shape", ["ple_input_ids"], ["turn_shape"]),
                helper.make_node("Gather", ["prefix_shape", zero], ["prefix_extent"]),
                helper.make_node("Gather", ["turn_shape", zero], ["turn_extent"]),
                helper.make_node("Add", ["prefix_extent", "turn_extent"], ["position_end"]),
                helper.make_node("Range", ["prefix_extent", "position_end", one], ["text_positions"]),
                helper.make_node("Unsqueeze", ["text_positions", "position_axis"], ["position_row"]),
                helper.make_node("Tile", ["position_row", "position_rows"], ["position_ids"]),
            ])
            port("position_ids", [4, "seq"], TensorProto.INT64)
        if not ep and index == cut:
            cut_node = len(nodes)
            nodes.extend([
                helper.make_node("Shape", ["ple_input_ids"], ["downstream_shape"]),
                helper.make_node("Gather", ["position_ids", weight("qsa", "zero")],
                                 ["downstream_row"]),
                helper.make_node("Reshape", ["downstream_row", "downstream_shape"],
                                 ["downstream_positions"]),
            ])
        rank_bounds = ((4, rank0_end), (rank0_end, rank1_end)) if ep else ((4, rank0_end),)
        for rank, bounds in enumerate(rank_bounds):
            first = len(nodes)
            def mapped(name):
                if name == "hcut":
                    return frontier[rank]
                if name == "tokens":
                    return name if ep else "ple_input_ids"
                if not ep and name == "qsa.new_positions.r0":
                    return "text_positions" if index < cut else "downstream_positions"
                return named(name)
            copy_nodes(kind, (node for node in source.node[slice(*bounds)]
                              if ep or "qsa.new_positions.r0" not in node.output), mapped)
            for node in nodes[first:]:
                if node.op_type == "MoeExpertPartialBf16Local":
                    node.input[1] = router.name
            if rank == 1 and not final:
                nodes.append(helper.make_node("MoeShared", [named(layer + "_m_mixed.r1"),
                    *[weight(kind, layer + key) for key in ("_msg", "_msu", "_msd", "_mg")],
                    weight(kind, "shared_config")], [named("shared1")], domain=layers.DOMAIN))
            owner = f".r{rank}"
            rank_states = []
            for value in source.input[1:]:
                if not value.name.endswith(owner):
                    continue
                successor = value.name + ".next"
                if value.name.startswith("qsa.raw_past."):
                    successor = value.name.replace("raw_past", "raw_next")
                inputs.append(tensor_info(value, named(value.name)))
                successor_info = next(port for port in source.output if port.name == successor)
                outputs.append(tensor_info(successor_info, named(successor)))
                stage = rank if ep else int(mode == "pp2" and index >= cut)
                state_pairs[stage][named(value.name)] = named(successor)
                rank_states.append(named(value.name))
            group(named("expert" + str(rank)), rank, first, index, rank_states)
        if not ep:
            node = source.node[rank1_end - 1]
            nodes.append(helper.make_node("MoeExpertPartialBf16Local",
                [named(layer + "_m_mixed.r0"), router.name,
                 *[weight(kind, name) for name in node.input[2:]]],
                [named("partial1")], domain=layers.DOMAIN))
            port(named("partial1"), ["seq", layers.HIDDEN])
        for rank in range(2 if ep else 1):
            suffix = str(rank)
            partial, routed = named("partial" + suffix), named("routed" + suffix)
            port(partial, ["seq", layers.HIDDEN])
            port(routed, ["seq", layers.HIDDEN])
            first = len(nodes)
            nodes.append(helper.make_node("Add", [named("partial0"), named("partial1")], [routed]))
            group(named("sum" + suffix), rank, first, index)
            if rank == 1 and final:
                continue
            first = len(nodes)
            shared = named("shared" + suffix)
            hidden = named(f"{layer}_h1.r{rank}")
            injection = named(f"{layer}_m_injout.r{rank}")
            port(shared, ["seq", layers.HIDDEN])
            port(hidden, ["seq", layers.STREAMS, layers.HIDDEN])
            port(injection, ["seq", layers.STREAMS])
            next_hidden = named("hidden" + suffix)
            port(next_hidden, ["seq", layers.STREAMS, layers.HIDDEN])
            nodes.extend([
                helper.make_node("Add", [routed, shared], [named("moe" + suffix)]),
                helper.make_node("HcExpand", [hidden, named("moe" + suffix), injection,
                    weight(kind, "ecfg")], [next_hidden], domain=layers.DOMAIN),
            ])
            if final:
                nodes.extend([
                    helper.make_node("ReduceMean", [next_hidden, weight("gdn", "stream_axis")],
                                     ["head_input"], keepdims=0),
                    helper.make_node("MatMul", ["head_input", weight("gdn", "head")], ["logits"]),
                ])
            frontier[rank] = next_hidden
            group(named("output" + suffix), rank, first, index)
    outputs.append(tensor_info(baseline.output[-1], "logits"))
    if not ep:
        groups.clear()
        if mode == "pp2":
            groups.extend([
                dict(id="stage0", rank=0, layer=0, end=cut, state=list(state_pairs[0]),
                     nodes=list(range(cut_node))),
                dict(id="stage1", rank=1, layer=cut, end=layer_count, state=list(state_pairs[1]),
                     nodes=list(range(cut_node, len(nodes)))),
            ])
        else:
            group("full", 0, 0, 0, state_pairs[0])
            groups[0]["end"] = layer_count
    used_initializers = {name for node in nodes for name in node.input if name in initializers}
    graph = helper.make_graph(nodes, "Qwen4 EP2 toy stack" if ep else "Qwen4 serial toy stack",
                             inputs, outputs,
                             [value for name, value in initializers.items()
                              if name in used_initializers], value_info=intermediates.values())
    model = helper.make_model(graph, ir_version=8,
                              opset_imports=[helper.make_opsetid("", 18),
                                             helper.make_opsetid(layers.DOMAIN, 1)])
    onnx.checker.check_model(model)
    return model, dict(groups=groups, state_pairs=state_pairs, layers=layer_count, mode=mode)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--layers", default=40, type=int, choices=range(4, 41),
                        metavar="4..40")
    parser.add_argument("--catalog", type=Path, help="write deployment inputs using this native catalog")
    parser.add_argument("--mode", choices=("full", "pp2", "ep2"), default="ep2")
    parser.add_argument("--capture", nargs="?", const="outputs", choices=("outputs", "partials", "sums"),
                        help="capture Provider state and the named qualification tensors")
    args = parser.parse_args()
    if args.mode == "pp2" and args.layers != 40:
        parser.error("PP2 cut20 uses the forty-layer fixture")
    if args.capture and (args.catalog is None or (args.capture == "outputs") == (args.mode == "ep2")):
        parser.error("capture requires a catalog and outputs for FULL/PP2 or partials/sums for EP2")
    model, layout = compose(args.layers, args.mode)
    if args.catalog is None:
        if (args.output.parent / "model.onnx.data").exists():
            parser.error("use a new output directory for stack weights")
        onnx.save_model(model, args.output, save_as_external_data=True,
                        all_tensors_to_one_file=True, location="model.onnx.data", size_threshold=1024)
        args.output.with_suffix(".layout.json").write_text(json.dumps(layout, indent=2) + "\n")
    else:
        capture_outputs = []
        if args.capture == "outputs":
            if args.mode == "pp2":
                capture_outputs.append(["layer19.hidden0", "ple_input_ids", "position_ids"])
            capture_outputs.append(["logits"])
        elif args.capture:
            name = "partial" if args.capture == "partials" else "routed"
            capture_outputs = [[f"layer{index}.{name}{rank}" for index in range(args.layers)]
                               for rank in range(2)]
            capture_outputs[0].append("logits")
        layers.write_deployment_inputs(model, args.output, layer="stack", layer_count=args.layers,
                                       catalog_path=args.catalog, capture_outputs=capture_outputs)


if __name__ == "__main__":
    main()
