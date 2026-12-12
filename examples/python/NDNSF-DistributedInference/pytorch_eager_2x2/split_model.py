#!/usr/bin/env python3
"""Export the fully connected ONNX toy and its independent native Requester oracle."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import struct

import numpy as np


INPUT_DIM = 8
HIDDEN_DIM = 8
OUTPUT_DIM = 4


def make_input() -> np.ndarray:
    rng = np.random.default_rng(20260528)
    return rng.standard_normal((1, INPUT_DIM), dtype=np.float32)


def make_full_model() -> dict[str, np.ndarray]:
    rng = np.random.default_rng(20260528)
    return {
        "w0": rng.standard_normal((HIDDEN_DIM, INPUT_DIM), dtype=np.float32) * 0.2,
        "b0": rng.standard_normal((HIDDEN_DIM,), dtype=np.float32) * 0.05,
        "w1": rng.standard_normal((HIDDEN_DIM, HIDDEN_DIM), dtype=np.float32) * 0.2,
        "b1": rng.standard_normal((HIDDEN_DIM,), dtype=np.float32) * 0.05,
        "w2": rng.standard_normal((HIDDEN_DIM, HIDDEN_DIM), dtype=np.float32) * 0.2,
        "b2": rng.standard_normal((HIDDEN_DIM,), dtype=np.float32) * 0.05,
        "w3": rng.standard_normal((OUTPUT_DIM, HIDDEN_DIM), dtype=np.float32) * 0.2,
        "b3": rng.standard_normal((OUTPUT_DIM,), dtype=np.float32) * 0.05,
    }


def full_forward(model: dict[str, np.ndarray], x: np.ndarray) -> np.ndarray:
    h0 = np.maximum(x @ model["w0"].T + model["b0"], 0.0)
    h1 = np.maximum(h0 @ model["w1"].T + model["b1"], 0.0)
    h2 = np.maximum(h1 @ model["w2"].T + model["b2"], 0.0)
    return h2 @ model["w3"].T + model["b3"]


def _export_onnx(module, sample, path: Path, *, input_name: str, output_name: str) -> None:
    import torch

    module.eval()
    torch.onnx.export(
        module,
        sample,
        str(path),
        input_names=[input_name],
        output_names=[output_name],
        opset_version=17,
        dynamic_axes=None,
    )


def export_full_model(path: Path, model: dict[str, np.ndarray], sample: np.ndarray) -> None:
    import torch

    torch.set_num_threads(1)

    class FullFcOnnx(torch.nn.Module):
        def __init__(self, model: dict[str, np.ndarray]):
            super().__init__()
            self.register_buffer("w0", torch.from_numpy(model["w0"]).float())
            self.register_buffer("b0", torch.from_numpy(model["b0"]).float())
            self.register_buffer("w1", torch.from_numpy(model["w1"]).float())
            self.register_buffer("b1", torch.from_numpy(model["b1"]).float())
            self.register_buffer("w2", torch.from_numpy(model["w2"]).float())
            self.register_buffer("b2", torch.from_numpy(model["b2"]).float())
            self.register_buffer("w3", torch.from_numpy(model["w3"]).float())
            self.register_buffer("b3", torch.from_numpy(model["b3"]).float())

        def forward(self, x):
            h0 = torch.relu(x @ self.w0.T + self.b0)
            h1 = torch.relu(h0 @ self.w1.T + self.b1)
            h2 = torch.relu(h1 @ self.w2.T + self.b2)
            return h2 @ self.w3.T + self.b3

    _export_onnx(FullFcOnnx(model), torch.from_numpy(sample), path,
                 input_name="x", output_name="output")


def prepare_native_fixture(output: Path) -> None:
    """Export the original toy source, frozen request input and independent reference."""
    output.mkdir(parents=True, exist_ok=True)
    model = make_full_model()
    sample = make_input()
    graph = output / "fc-full.onnx"
    export_full_model(graph, model, sample)
    payload = sample.astype("<f4", copy=False).tobytes()
    # NDITB001, one float32 tensor named x, with the frozen batch and feature dimensions.
    header = struct.pack("<8sIIcII", b"NDITB001", 1, 1, b"x", 1, sample.ndim)
    dimensions = struct.pack("<" + "q" * sample.ndim, *sample.shape)
    (output / "input.bin").write_bytes(header + dimensions + struct.pack("<Q", len(payload)) + payload)
    (output / "options.json").write_text("{}\n", encoding="utf-8")
    reference = full_forward(model, sample)
    oracle = {"tensor": "output", "float32": reference.ravel().tolist(),
              "shape": list(reference.shape), "atol": 1e-5, "rtol": 0.0}
    (output / "oracle.json").write_text(json.dumps(oracle) + "\n", encoding="utf-8")
    print(f"PYTORCH_2X2_NATIVE_FIXTURE_OK path={output}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out-dir", required=True, type=Path)
    args = parser.parse_args()
    prepare_native_fixture(args.out_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
