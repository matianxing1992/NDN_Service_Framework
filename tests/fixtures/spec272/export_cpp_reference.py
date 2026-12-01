#!/usr/bin/env python3
"""Export the independent Spec272 DeepSeek-V4.1 toy reference for the C++ runner test.

The C++ whole-region test must compare the real native runner against the same
independent NumPy oracle that ``check_fixture.py`` already uses, without linking
NumPy, ONNX or Python into the test binary.  This script materialises the frozen
oracle as a small, explicitly described binary package:

    generated/cpp_reference/
    ├── index.json                      # every artifact/step tensor, dtype, shape,
    │                                   # little-endian C-order offset and sha256
    └── tensors/<case>/<artifact>/step<k>.bin

Every compared value comes from ``reference.npz`` / ``reference_expected.json``
(produced by ``eager_reference.py``), never from an ONNX Runtime output.  The
step tensors are exactly the ones the fixture contract compares:

  * ``logits`` for artifacts with a head (every position, not just the last);
  * the stage boundary ``epoch_output.h`` / ``epoch_output.pre_mix``;
  * every state successor declared in ``facts.json``.

The package is deliberately redundant with ``reference.npz`` so the C++ test
depends only on a documented, portable format.  ``index.json`` is deterministic
(no timestamps) and each ``.bin`` file carries its own sha256.

Run directly, or as part of ``check_fixture.py`` (which exports after PASS):

    $PY export_cpp_reference.py [--generated generated]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
DEFAULT_GENERATED = HERE / "generated"

SCHEMA = "ndnsf.spec272.deepseek_v41_toy.cpp_reference/1"
ARTIFACTS = ["full", "role0", "role1"]
CASES = ["main", "short"]

# Only native little-endian dtypes are exported; the C++ reader is a byte-level
# loader, not a NumPy compatibility layer.
EXPORT_DTYPES = {
    "float32": np.dtype("<f4"),
    "int64": np.dtype("<i8"),
    "bool": np.dtype("?"),
}


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def reference_key(case: str, step: int, slot: dict) -> str:
    """Key of a state successor in reference.npz, matching check_fixture.py."""
    if slot["kind"] == "engram_tail":
        return f"{case}.step{step}.engram_tail"
    return f"{case}.step{step}.state{slot['layer']}.{slot['kind']}"


def export_artifact(generated: Path, meta: dict) -> dict:
    """Describe one artifact's ports and state slots using C++-readable values."""
    state_inputs = [slot["name"] for slot in meta["state_slots"]]
    state_outputs = [slot["successor"] for slot in meta["state_slots"]]
    state_inputs_set = set(state_inputs)
    state_outputs_set = set(state_outputs)

    def port(value: dict) -> dict:
        shape = [-1 if isinstance(dim, str) else int(dim) for dim in value["shape"]]
        return {"name": value["name"], "dtype": value["dtype"], "shape": shape}

    slots = []
    for slot in meta["state_slots"]:
        compare = slot["compare"]
        descriptor = {
            "input": slot["name"],
            "output": slot["successor"],
            "dtype": slot["dtype"],
            "shape": [int(dim) for dim in slot["shape"]],
            "kind": slot["kind"],
            "compare": {"mode": compare["mode"]},
        }
        if "cursor" in compare:
            descriptor["compare"]["cursor"] = compare["cursor"]
        if "ratio" in compare:
            descriptor["compare"]["ratio"] = int(compare["ratio"])
        slots.append(descriptor)

    return {
        "file": meta["file"],
        "file_sha256": sha256_file(generated / meta["file"]),
        "layers": [int(meta["layers"][0]), int(meta["layers"][1])],
        "has_logits": bool(meta["has_head"]),
        "has_epoch_boundary": bool(meta["has_embed"]),
        "inputs": [port(value) for value in meta["inputs"]],
        "outputs": [port(value) for value in meta["outputs"]],
        "state_slots": slots,
        "non_state_inputs": [value["name"] for value in meta["inputs"]
                             if value["name"] not in state_inputs_set],
        "non_state_outputs": [value["name"] for value in meta["outputs"]
                              if value["name"] not in state_outputs_set],
    }


def export_case(artifacts: dict, reference_expected: dict, arrays: dict,
                case: str, out_root: Path, *, cross_group: bool = False) -> dict:
    case_meta = reference_expected["cases"][case]
    descriptors = {}
    for artifact, meta in artifacts.items():
        steps = []
        for step in case_meta["steps"]:
            index = int(step["step"])
            input_ids = [int(token) for token in step["input_ids"]]
            tensors = []
            payloads = []

            def add(kind: str, graph_output: str, ref_key: str, array) -> None:
                array = np.asarray(array)
                dtype_text = str(array.dtype)
                if dtype_text not in EXPORT_DTYPES:
                    raise ValueError(f"unsupported reference dtype {dtype_text} for {ref_key}")
                dtype = EXPORT_DTYPES[dtype_text]
                contiguous = np.ascontiguousarray(array, dtype=dtype)
                data = contiguous.tobytes(order="C")
                tensors.append({
                    "kind": kind,
                    "graph_output": graph_output,
                    "ref_key": ref_key,
                    "dtype": dtype_text,
                    "shape": [int(dim) for dim in contiguous.shape],
                    "elements": int(contiguous.size),
                    "offset": int(sum(entry["bytes"] for entry in tensors)),
                    "bytes": len(data),
                })
                payloads.append(data)

            prefix = f"{case}.step{index}"
            for name, suffix in meta.get("rank_outputs", {}).items():
                key = f"{prefix}.{suffix}"
                add("rank_output", name, key, arrays[key])
            if meta["has_head"]:
                add("logits", f"{artifact}.logits", f"{prefix}.logits",
                    arrays[f"{prefix}.logits"])
            if cross_group and artifact == "role0":
                for name, field in (("h", "layer1.h_out"), ("pre_mix", "layer1.pre_mix_out"),
                                    ("compress_idx", "layer1.compress_idx"),
                                    ("compress_kv", "state1.compress_kv"),
                                    ("index_k", "state1.index_k"),
                                    ("compress_len", "state1.compress_len")):
                    key = f"{prefix}.{field}"
                    add("epoch_boundary", "role0.epoch_output.L1." + name, key, arrays[key])
                add("epoch_boundary", "role0.epoch_output.window_cursor", f"{prefix}.start_pos",
                    np.array([step["start_pos"]], dtype=np.int64))
                tail = next(slot for slot in meta["state_slots"] if slot["kind"] == "engram_tail")
                key = f"{case}.step{index - 1}.engram_tail"
                previous_tail = (arrays[key] if index else
                                 np.full(tail["shape"], tail["init"]["value"], dtype=np.int64))
                add("epoch_boundary", "role0.epoch_output.engram_tail",
                    key if index else "initial_engram_tail", previous_tail)
            elif meta["has_embed"] and not cross_group:
                add("epoch_boundary", f"{artifact}.epoch_output.h",
                    f"{prefix}.boundary.h", arrays[f"{prefix}.boundary.h"])
                add("epoch_boundary", f"{artifact}.epoch_output.pre_mix",
                    f"{prefix}.boundary.pre_mix", arrays[f"{prefix}.boundary.pre_mix"])
            for slot in meta["state_slots"]:
                key = reference_key(case, index, slot)
                add("state", slot["successor"], key, arrays[key])

            step_dir = out_root / "tensors" / case / artifact
            step_dir.mkdir(parents=True, exist_ok=True)
            bin_path = step_dir / f"step{index}.bin"
            payload = b"".join(payloads)
            bin_path.write_bytes(payload)
            for entry in tensors:
                if entry["offset"] + entry["bytes"] > len(payload):  # pragma: no cover
                    raise AssertionError("tensor offset escaped its step payload")
            steps.append({
                "step": index,
                "input_ids": input_ids,
                "seq": len(input_ids),
                "expected_token": int(step["next_token"]),
                "bin": str(bin_path.relative_to(out_root)),
                "bin_sha256": sha256_bytes(payload),
                "bin_bytes": len(payload),
                "tensors": tensors,
            })
        descriptors[artifact] = {"steps": steps}
    return {
        "prompt": [int(token) for token in case_meta["prompt"]],
        "tokens": [int(token) for token in case_meta["tokens"]],
        "expected_outputs": int(case_meta["num_outputs"]),
        "artifacts": descriptors,
    }


def cross_group_artifacts(generated: Path, full: dict) -> dict:
    from export_catalog import CANONICAL_SOURCE_FILE, CROSS_GROUP_CUT

    source = "cross-group/" + CANONICAL_SOURCE_FILE
    if not (generated / source).is_file():
        raise ValueError("cross-group canonical source is missing; run export_catalog.py first")
    artifacts = {}
    for role, begin, end in (("role0", 0, CROSS_GROUP_CUT),
                             ("role1", CROSS_GROUP_CUT, full["layers"][1])):
        slots = []
        for template in full["state_slots"]:
            layer = template["layer"]
            if not (role == "role0" if layer is None else begin <= layer < end):
                continue
            slot = dict(template)
            for field in ("name", "successor"):
                slot[field] = role + template[field][len("full"):]
            slots.append(slot)
        artifacts[role] = {"file": source, "layers": [begin, end],
                           "has_embed": begin == 0, "has_head": end == full["layers"][1],
                           "state_slots": slots}
    return artifacts


def export(generated: Path, out_root: Path | None = None, *, cross_group: bool = False,
           rank_artifacts: dict | None = None) -> dict:
    """Write the C++ reference package and return its index (also written to disk)."""
    facts = json.loads((generated / "facts.json").read_text())
    reference_expected = json.loads((generated / "reference_expected.json").read_text())
    arrays = dict(np.load(generated / "reference.npz"))
    if cross_group:
        artifacts = cross_group_artifacts(generated, facts["artifacts"]["full"])
        out_root = out_root or (generated / "cross-group" / "cpp_reference")
        descriptors = {name: {"file": meta["file"], "layers": meta["layers"],
                              "file_sha256": sha256_file(generated / meta["file"]),
                              "has_logits": meta["has_head"]}
                       for name, meta in artifacts.items()}
    else:
        artifacts = {name: facts["artifacts"][name] for name in ARTIFACTS}
        out_root = out_root or (generated / "cpp_reference")
        descriptors = {name: export_artifact(generated, meta) for name, meta in artifacts.items()}
    if rank_artifacts:
        artifacts.update(rank_artifacts)
        for name, meta in rank_artifacts.items():
            descriptors[name] = {
                "file": meta["file"], "file_sha256": sha256_file(generated / meta["file"]),
                "layers": meta["layers"], "has_logits": False,
            }
    if out_root.exists():
        shutil.rmtree(out_root)
    out_root.mkdir(parents=True)

    index = {
        "schema": SCHEMA,
        "atol": float(facts["compare"]["atol"]),
        "rtol": float(facts["compare"]["rtol"]),
        "formula": facts["compare"]["formula"],
        "byte_order": "little-endian",
        "layout": "C-order (row-major)",
        "artifacts": descriptors,
        "cases": {case: export_case(artifacts, reference_expected, arrays,
                                   case, out_root, cross_group=cross_group)
                  for case in CASES},
    }
    index_path = out_root / "index.json"
    index_path.write_text(json.dumps(index, indent=1, sort_keys=True) + "\n")
    total_tensors = sum(len(step["tensors"])
                        for case in index["cases"].values()
                        for artifact in case["artifacts"].values()
                        for step in artifact["steps"])
    index["_summary"] = {
        "case_count": len(index["cases"]),
        "artifact_count": len(index["artifacts"]),
        "step_count": sum(len(artifact["steps"])
                          for case in index["cases"].values()
                          for artifact in case["artifacts"].values()),
        "tensor_count": total_tensors,
        "total_bytes": sum(path.stat().st_size for path in out_root.rglob("*.bin")),
    }
    return index


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generated", type=Path, default=DEFAULT_GENERATED)
    parser.add_argument("--out", type=Path, default=None)
    parser.add_argument("--cross-group", action="store_true",
                        help="export the eight live cut=2 boundaries for the native oracle")
    args = parser.parse_args(argv)
    index = export(args.generated, args.out, cross_group=args.cross_group)
    print("cpp_reference: ok  " + json.dumps(index["_summary"], sort_keys=True))
    for artifact in (() if args.cross_group else ARTIFACTS):
        meta = index["artifacts"][artifact]
        print(f"  {artifact:5s} states={len(meta['state_slots']):2d} "
              f"inputs={len(meta['inputs']):2d} outputs={len(meta['outputs']):3d} "
              f"non_state_in={len(meta['non_state_inputs'])} "
              f"non_state_out={len(meta['non_state_outputs'])}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
