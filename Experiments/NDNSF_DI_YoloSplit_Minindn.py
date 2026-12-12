#!/usr/bin/env python3
"""Run two-stage YOLO source partitioning through installed native MiniNDN."""

from pathlib import Path

from native_deployment_entrypoint import run_pipeline


FIXTURE_EXPORTER = (Path(__file__).resolve().parents[1] /
                    "examples/python/NDNSF-DistributedInference/yolo_split/split_model.py")


if __name__ == "__main__":
    raise SystemExit(run_pipeline(stages=2, graph_name="full.onnx", exporter=FIXTURE_EXPORTER,
                                  marker="YOLO_SPLIT_MININDN_OK"))
