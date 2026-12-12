#!/usr/bin/env python3
"""Run the four-stage FC toy through an installed native MiniNDN deployment."""

from pathlib import Path

from native_deployment_entrypoint import run_pipeline


FIXTURE_EXPORTER = (Path(__file__).resolve().parents[1] /
                    "examples/python/NDNSF-DistributedInference/pytorch_eager_2x2/split_model.py")


if __name__ == "__main__":
    raise SystemExit(run_pipeline(stages=4, graph_name="fc-full.onnx", exporter=FIXTURE_EXPORTER,
                                  marker="PYTORCH_2X2_MININDN_OK"))
