#!/usr/bin/env python3
"""Split YOLO and emit NDNSF-DistributedInference deployment policy."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import shutil
import struct

import numpy as np
import torch

from yolo_split_lib import (
    DEFAULT_INPUT_SIZE,
    YoloFull,
    export_yolo_split_onnx,
    load_provider_profiles,
    load_yolo_model,
    make_input,
    make_ort_session,
    yolo_splitter_output,
)


def export_native_fixture(output: Path, model: str, size: int, input_file: Path | None) -> None:
    """Freeze one portable source graph, input and unsplit ONNX Runtime reference."""
    output.mkdir(parents=True, exist_ok=True)
    source = Path(model)
    graph = output / "full.onnx"
    values = np.load(input_file, allow_pickle=False) if input_file else make_input(size).numpy()
    values = np.asarray(values, dtype="<f4")
    if source.suffix == ".onnx":
        if source.resolve() != graph.resolve():
            shutil.copyfile(source, graph)
    else:
        _, loaded = load_yolo_model(model)
        torch.onnx.export(YoloFull(loaded).eval(), torch.from_numpy(values), str(graph),
                          input_names=["images"], output_names=["predictions"], opset_version=17)
    session = make_ort_session(graph)
    input_description, = session.get_inputs()
    output_description, = session.get_outputs()
    reference, = session.run([output_description.name], {input_description.name: values})
    if reference.dtype != np.float32 or not np.isfinite(reference).all():
        raise ValueError("The native YOLO oracle requires a finite float32 output")
    name = input_description.name.encode("utf-8")
    payload = values.tobytes()
    header = struct.pack("<8sII", b"NDITB001", 1, len(name)) + name
    shape = struct.pack("<II" + "q" * values.ndim, 1, values.ndim, *values.shape)
    (output / "input.bin").write_bytes(header + shape + struct.pack("<Q", len(payload)) + payload)
    (output / "options.json").write_text("{}\n", encoding="utf-8")
    oracle = {"tensor": output_description.name, "float32": reference.ravel().tolist(),
              "shape": list(reference.shape), "atol": 1e-3, "rtol": 0.0}
    (output / "oracle.json").write_text(json.dumps(oracle) + "\n", encoding="utf-8")
    print(f"YOLO_SPLIT_NATIVE_FIXTURE_OK path={output}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--model", default="yolo26n.pt")
    parser.add_argument("--input-size", type=int, default=DEFAULT_INPUT_SIZE)
    parser.add_argument("--out-dir", default="/tmp/ndnsf-yolo-split")
    parser.add_argument("--policy", default="",
                        help="Generated yolo_policy.yaml path")
    parser.add_argument("--trust-anchor-file", default="",
                        help="root certificate the generated policy pins as its trust anchor")
    parser.add_argument("--auto-split", action="store_true",
                        help="Select the 2-stage split with the ONNX planner")
    parser.add_argument("--provider-profile", default="",
                        help="optional experimental JSON provider profile list; "
                             "default assumes homogeneous providers")
    parser.add_argument("--native-fixture", action="store_true",
                        help="export one source graph and independent native Requester inputs")
    parser.add_argument("--input-npy", type=Path, help="frozen input tensor for --native-fixture")
    args = parser.parse_args()

    output_dir = Path(args.out_dir)
    if args.native_fixture:
        if args.policy or args.trust_anchor_file or args.auto_split or args.provider_profile:
            parser.error("--native-fixture leaves policy and cut selection to the native deployment")
        export_native_fixture(output_dir, args.model, args.input_size, args.input_npy)
        return 0
    if args.input_npy is not None:
        parser.error("--input-npy requires --native-fixture")
    profiles = load_provider_profiles(args.provider_profile) if args.provider_profile else None
    exported = export_yolo_split_onnx(
        args.model,
        output_dir,
        args.input_size,
        auto_split=args.auto_split,
        provider_profiles=profiles,
    )
    splitter_output = yolo_splitter_output(exported, trust_anchor_file=args.trust_anchor_file)
    policy_path = Path(args.policy) if args.policy else output_dir / "yolo_policy.yaml"
    splitter_output.write_policy_config(policy_path)

    service = splitter_output.service("/AI/YOLO/SplitInference")
    print("YOLO_SPLIT_POLICY", policy_path)
    print(
        "YOLO_SPLIT_SELECTED",
        f"source={exported.get('split_source', 'yolo-fixed')}",
        f"split={exported['split']}",
        f"saved_indices={exported['saved_indices']}",
    )
    if exported.get("onnx_graph_summary"):
        print("YOLO_SPLIT_ONNX_GRAPH_SUMMARY", exported["onnx_graph_summary"])
        print(
            "YOLO_SPLIT_PLANNER_SELECTED",
            f"cut_after_node={exported.get('planner_selected_cut_after_node')}",
            f"node={exported.get('planner_selected_node')}",
            f"score={float(exported.get('planner_selected_score', 0.0)):.3f}",
            f"compute_imbalance={float(exported.get('planner_selected_compute_imbalance', 0.0)):.3f}",
        )
    for artifact in service.artifacts:
        print(
            "YOLO_SPLIT_ARTIFACT",
            artifact.role,
            artifact.artifact_name,
            artifact.path,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
