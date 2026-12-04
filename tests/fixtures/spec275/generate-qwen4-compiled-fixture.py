#!/usr/bin/env python3
"""Prepare synthetic external weights for the production Qwen4 graph compiler."""

import argparse
import hashlib
import json
import math
from pathlib import Path
import runpy
import sys

import numpy as np
import onnx
from onnx import TensorProto as T


FIXTURE_PLE_ROWS = 1024


def fixture_config(path, small):
    config = json.loads(path.read_bytes())["text_config"]
    if small:
        config.update(hidden_size=64, hc_lowrank=8, vocab_size=256, eos_token_id=255,
                      head_dim=8, num_attention_heads=8, num_key_value_heads=1,
                      linear_num_key_heads=4, linear_num_value_heads=8, linear_key_head_dim=4,
                      linear_value_head_dim=4, moe_intermediate_size=4,
                      shared_expert_intermediate_size=16, ple_embed_dim=128,
                      ngram_vocab_size_base=17, indexer_n_heads=1, indexer_head_dim=8,
                      indexer_budget=8)
        config["rope_parameters"] = dict(rope_theta=10000, partial_rotary_factor=0.5,
                                         mrope_section=[1, 1, 0])
    return config


def write_weights(compiler, config, directory, small):
    module_path = compiler.parent
    sys.path.insert(0, str(module_path))
    api = runpy.run_path(str(compiler))
    rng = np.random.default_rng(275)
    destination = directory / api["SIDE_CAR"]
    table = onnx.GraphProto(name="qwen4-external-initializers")
    extent = 0
    with destination.open("xb") as stream:
        def add(name, dims):
            nonlocal extent
            size = 2 * math.prod(dims)
            tensor = table.initializer.add(name=name, dims=dims, data_type=T.BFLOAT16,
                                           data_location=T.EXTERNAL)
            for key, value in (("location", destination.name), ("offset", extent), ("length", size)):
                tensor.external_data.add(key=key, value=str(value))
            if small:
                values = rng.uniform(-0.1, 0.1, dims).astype("<f4")
                bits = values.view("<u4")
                stream.write(((bits + 0x7fff + ((bits >> 16) & 1)) >> 16).astype("<u2").tobytes())
            extent += size
            return tensor

        class Fixture(api["FullGraph"]):
            def weight(self, name, shape, **kwargs):
                if name not in self.weights:
                    self.weights[name] = add(name, shape)
                self.sidecar_bytes = extent
                return super().weight(name, shape, **kwargs)

        ple_rows = FIXTURE_PLE_ROWS if small else 160003584
        add(api["PLE_TABLE"], [ple_rows, config["ple_embed_dim"] // 16])
        Fixture(config, table.initializer, extent, ple_rows).compile()
        stream.truncate(extent)

    table_bytes = table.SerializeToString(deterministic=True)
    (directory / "initializers.pb").write_bytes(table_bytes)
    if small:
        digest = hashlib.sha256(destination.read_bytes()).hexdigest()
    else:
        # The full-size sparse test supplies geometry only. Leave its source digest unqualified.
        digest = "0" * 64
    revision = "spec275-compiled-fixture-v1" if small else api["REVISION"]
    receipt = dict(revision=revision, files={
        "canonicalWeights": dict(path=destination.name, bytes=extent, sha256=digest),
        "initializerTable": dict(path="initializers.pb", bytes=len(table_bytes),
                                 sha256=hashlib.sha256(table_bytes).hexdigest()),
    })
    return api, receipt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--sparse-full-shapes", action="store_true")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir()
    weights = output / "weights"
    weights.mkdir()
    small = not args.sparse_full_shapes
    config = fixture_config(args.config, small)
    api, receipt = write_weights(args.compiler.resolve(), config, weights, small)
    (output / "weights-receipt.json").write_text(json.dumps(receipt) + "\n")
    if small:
        result = api["export"](config, weights, receipt, output / "graph", ple_rows=FIXTURE_PLE_ROWS)
        print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
