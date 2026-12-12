#!/usr/bin/env python3
"""Qualify native ONNX fan-in and fan-out with a small MiniNDN deployment."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import struct
import sys

from native_deployment_entrypoint import run_pipeline


DEPENDENCIES = ((0, 1), (0, 2), (1, 3), (2, 3))


def prepare_fixture(output: Path) -> None:
    """Write one ONNX source, its application input and an independent reference."""
    import numpy as np
    import onnx
    from onnx import TensorProto, helper

    output.mkdir(parents=True, exist_ok=True)
    value = np.asarray([[1.0, 2.0, 3.0]], dtype="<f4")
    nodes = [
        helper.make_node("Add", ["x", "one"], ["a"], name="source-add"),
        helper.make_node("Mul", ["x", "two"], ["b"], name="source-mul"),
        helper.make_node("Mul", ["a", "three"], ["left"], name="left"),
        helper.make_node("Add", ["b", "five"], ["right"], name="right"),
        helper.make_node("Add", ["left", "right"], ["y"], name="join"),
    ]
    constants = [
        helper.make_tensor(name, TensorProto.FLOAT, [1], [constant])
        for name, constant in (("one", 1), ("two", 2), ("three", 3), ("five", 5))
    ]
    graph = helper.make_graph(
        nodes, "fan-in-fan-out",
        [helper.make_tensor_value_info("x", TensorProto.FLOAT, [1, 3])],
        [helper.make_tensor_value_info("y", TensorProto.FLOAT, [1, 3])],
        initializer=constants,
    )
    model = helper.make_model(graph, ir_version=8, opset_imports=[helper.make_opsetid("", 17)])
    onnx.checker.check_model(model)
    onnx.save_model(model, output / "full.onnx")
    payload = value.tobytes()
    header = struct.pack("<8sIIcIIqqQ", b"NDITB001", 1, 1, b"x", 1, 2, 1, 3, len(payload))
    (output / "input.bin").write_bytes(header + payload)
    (output / "options.json").write_text("{}\n", encoding="utf-8")
    expected = (value + 1.0) * 3.0 + (value * 2.0 + 5.0)
    oracle = {"tensor": "y", "shape": list(expected.shape), "float32": expected.ravel().tolist(),
              "atol": 1e-6, "rtol": 0.0}
    (output / "oracle.json").write_text(json.dumps(oracle) + "\n", encoding="utf-8")
    print(f"ONNX_EXECUTOR_FIXTURE_OK path={output}")


def main() -> int:
    if any(argument.partition("=")[0] == "--prepare-fixture" for argument in sys.argv[1:]):
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("--prepare-fixture", required=True, type=Path)
        args = parser.parse_args()
        prepare_fixture(args.prepare_fixture)
        return 0
    return run_pipeline(stages=4, graph_name="full.onnx", exporter=Path(__file__),
                        marker="ONNX_EXECUTOR_FANIN_FANOUT_OK", dependencies=DEPENDENCIES)


if __name__ == "__main__":
    raise SystemExit(main())
