#!/usr/bin/env python3
"""Run generator -> independent NumPy reference -> ONNX Runtime and compare.

Pipeline (each step is a separate process except the ORT comparison):

  1. ``generate_deepseek_v41_toy.py``  rebuilds the deterministic toy artifacts and facts.
  2. ``eager_reference.py``            computes the independent eager reference from facts +
                                       weights only (never reads ONNX).
  3. this script                       loads the ONNX artifacts, runs prefill + the frozen
                                       decode steps on ORT (CPU FP32, single threaded) and
                                       compares every step against the reference.

Comparison contract (frozen in facts.json):
  * float tensors: ``abs(actual - reference) <= atol + rtol * abs(reference)``
  * discrete tensors: exact equality (greedy token ids, top-k indices, candidate bitmap,
    compress_len/cursor, MoE expert indices, Engram hash ids and tail)
  * per-step float logits for every position (including the last prefill query), per-layer
    h/pre_mix and attention tensors, per-slot state successors with the declared valid
    regions.

Both the whole-graph artifact and the two role artifacts ([0,4) / [4,8) with the mHC
h/pre_mix epoch handoff) are compared against the same reference, plus a short-prompt case
that exercises the zero-visible-compressed-history path.

Negative controls prove the comparison is sensitive: the frozen tie rule (ArgMax
select_last_index=0), an all-tie case, and a same-shape state-pair swap that must be caught.
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path

import numpy as np
import onnx
import onnxruntime as ort
from onnx import numpy_helper

HERE = Path(__file__).resolve().parent
DEFAULT_GENERATED = HERE / "generated"

ARTIFACT_ORDER = ["role0", "role1", "full"]
ENGINEERED_CASES = ["main", "short"]

# tensor kinds compared per layer (diagnostics) with their comparison discipline
DIAG_FLOAT = ["h_out", "pre_mix_out", "attn_out", "attn_o", "q_rope", "kv_rope",
              "moe_weights"]
DIAG_INT = ["window_pos", "moe_experts", "compress_idx", "compress_len"]
DIAG_BOOL = ["candidates"]
ENGRAM_INT = ["hash_ids"]
ENGRAM_FLOAT = ["gate"]


def sha256_file(path: Path) -> str:
    import hashlib
    return hashlib.sha256(path.read_bytes()).hexdigest()


def initializer_digest(model: onnx.ModelProto) -> str:
    import hashlib
    entries = []
    for init in model.graph.initializer:
        arr = numpy_helper.to_array(init)
        entries.append((init.name, str(arr.dtype), tuple(arr.shape), arr.tobytes()))
    entries.sort(key=lambda e: e[0])
    h = hashlib.sha256()
    for name, dtype, shape, payload in entries:
        h.update(name.encode())
        h.update(b"|" + dtype.encode() + b"|" + str(shape).encode() + b"|")
        h.update(hashlib.sha256(payload).digest() + b"\n")
    return h.hexdigest()


class Comparison:
    """Accumulates element counts, float error statistics and discrete mismatches."""

    def __init__(self, atol: float, rtol: float):
        self.atol = float(atol)
        self.rtol = float(rtol)
        self.float_counts: dict[str, int] = {}
        self.int_counts: dict[str, int] = {}
        self.float_max_abs: dict[str, float] = {}
        self.float_max_excess: dict[str, float] = {}
        self.discrete_mismatches: dict[str, int] = {}
        self.mismatches: list[dict] = []
        self.steps: dict[str, int] = {}
        self.step_elements: dict[tuple, int] = {}
        self.layer_elements: dict[tuple, int] = {}
        self.kind_elements: dict[tuple, int] = {}

    def _bump(self, kind: str, where: dict, count: int):
        art = where.get("artifact")
        step = where.get("step")
        layer = where.get("layer")
        if art is not None and step is not None:
            key = (art, int(step))
            self.step_elements[key] = self.step_elements.get(key, 0) + count
        if art is not None and layer is not None:
            key = (art, int(layer))
            self.layer_elements[key] = self.layer_elements.get(key, 0) + count
        if art is not None:
            key = (art, kind)
            self.kind_elements[key] = self.kind_elements.get(key, 0) + count

    def _record_mismatch(self, where: dict, detail: str):
        if len(self.mismatches) < 40:
            item = dict(where)
            item["detail"] = detail
            self.mismatches.append(item)

    def float(self, kind: str, where: dict, actual: np.ndarray, ref: np.ndarray):
        actual = np.asarray(actual)
        ref = np.asarray(ref, np.float32) if not isinstance(ref, np.ndarray) else ref
        if actual.shape != ref.shape:
            self._record_mismatch(where | {"kind": kind},
                                  f"shape mismatch actual={actual.shape} reference={ref.shape}")
            return
        if actual.size == 0:
            return
        a = actual.astype(np.float64)
        r = ref.astype(np.float64)
        diff = np.abs(a - r)
        allowed = self.atol + self.rtol * np.abs(r)
        excess = diff - allowed
        n = int(actual.size)
        self.float_counts[kind] = self.float_counts.get(kind, 0) + n
        self._bump(kind, where, n)
        worst_abs = float(np.max(diff))
        worst_excess = float(np.max(excess))
        self.float_max_abs[kind] = max(self.float_max_abs.get(kind, 0.0), worst_abs)
        self.float_max_excess[kind] = max(self.float_max_excess.get(kind, -np.inf),
                                          worst_excess)
        if not np.isfinite(a).all() or not np.isfinite(r).all():
            self._record_mismatch(where | {"kind": kind}, "non-finite value encountered")
            return
        if worst_excess > 0.0:
            flat = int(np.argmax(excess))
            idx = np.unravel_index(flat, actual.shape)
            self._record_mismatch(where | {"kind": kind}, (
                f"float violation at index {tuple(int(i) for i in idx)}: "
                f"actual={float(a[idx])!r} reference={float(r[idx])!r} "
                f"|a-r|={float(diff[idx])!r} allowed={float(allowed[idx])!r} "
                f"max_excess={worst_excess!r} max_abs={worst_abs!r}"))

    def discrete(self, kind: str, where: dict, actual: np.ndarray, ref: np.ndarray):
        actual = np.asarray(actual)
        ref = np.asarray(ref)
        if actual.shape != ref.shape:
            self._record_mismatch(where | {"kind": kind},
                                  f"shape mismatch actual={actual.shape} reference={ref.shape}")
            return
        if actual.size == 0:
            return
        self.int_counts[kind] = self.int_counts.get(kind, 0) + int(actual.size)
        self._bump(kind, where, int(actual.size))
        bad = actual != ref
        if bad.any():
            self.discrete_mismatches[kind] = (self.discrete_mismatches.get(kind, 0)
                                              + int(bad.sum()))
            idx = np.unravel_index(int(np.argmax(bad)), actual.shape)
            self._record_mismatch(where | {"kind": kind}, (
                f"discrete mismatch at index {tuple(int(i) for i in idx)}: "
                f"actual={actual[idx]!r} reference={ref[idx]!r} "
                f"mismatched={int(bad.sum())}/{int(actual.size)}"))

    def note_step(self, artifact: str):
        self.steps[artifact] = self.steps.get(artifact, 0) + 1


def build_feed(artifact_meta, facts, states, input_ids, epoch_inputs, seq):
    pref = artifact_meta["id"]
    feed = {f"{pref}.input_ids": np.asarray([input_ids], np.int64)}
    if not artifact_meta["has_embed"]:
        feed[f"{pref}.epoch_input.h"] = epoch_inputs["h"]
        feed[f"{pref}.epoch_input.pre_mix"] = epoch_inputs["pre_mix"]
    for slot in artifact_meta["state_slots"]:
        feed[slot["name"]] = states[slot["name"]]
    return feed


def initial_states(artifact_meta, facts):
    states = {}
    for slot in artifact_meta["state_slots"]:
        init = slot["init"]
        if init["kind"] == "zeros":
            value = np.zeros(slot["shape"], np.float32)
        elif init["kind"] == "neg_inf":
            value = np.full(slot["shape"], -np.inf, np.float32)
        elif init["kind"] == "value":
            dtype = np.int64 if slot["dtype"] == "int64" else np.float32
            value = np.full(slot["shape"], init["value"], dtype)
        else:  # pragma: no cover
            raise ValueError(init["kind"])
        states[slot["name"]] = value
    return states


def state_valid_region(slot, outputs, facts):
    """Return the physically valid prefix row count of a state tensor."""
    compare = slot["compare"]
    kind = slot["kind"]
    if compare["mode"] == "exact":
        return None
    cursor = int(np.asarray(outputs[compare["cursor"]]).reshape(-1)[0])
    if kind == "window_kv":
        return min(cursor, int(slot["shape"][1]))
    if kind in ("kv_state", "score_state"):
        return cursor % int(compare["ratio"])
    return None


def compare_artifact(comp, facts, artifact_meta, case, ref_arrays, ref_meta,
                     epoch_feeds, session, collect_epoch=None, first_failure_holder=None):
    """Run one artifact over all steps of a case and compare against the reference."""
    art = artifact_meta["id"]
    states = initial_states(artifact_meta, facts)
    epoch_outputs = {}
    ref_steps = ref_meta["steps"]
    for step in ref_steps:
        k = int(step["step"])
        input_ids = step["input_ids"]
        seq = len(input_ids)
        feed = build_feed(artifact_meta, facts, states, input_ids,
                          epoch_feeds.get(k, {}), seq)
        out = session.run(None, feed)
        outs = dict(zip([o.name for o in session.get_outputs()], out))
        prefix = f"{case}.step{k}"
        where_base = {"artifact": art, "case": case, "step": k}
        # ---- diagnostics per layer -------------------------------------------
        lo, hi = artifact_meta["layers"]
        for i in range(lo, hi):
            ref_layer = f"{prefix}.layer{i}"
            for kind in DIAG_FLOAT:
                key = f"{ref_layer}.{kind}"
                if key in ref_arrays:
                    comp.float(f"diag.{kind}", where_base | {"layer": i},
                               outs[f"{art}.diag.L{i}.{kind}"], ref_arrays[key])
            for kind in DIAG_INT:
                key = f"{ref_layer}.{kind}"
                if key in ref_arrays:
                    comp.discrete(f"diag.{kind}", where_base | {"layer": i},
                                  outs[f"{art}.diag.L{i}.{kind}"], ref_arrays[key])
            if f"{ref_layer}.candidates" in ref_arrays:
                comp.discrete("diag.candidates", where_base | {"layer": i},
                              outs[f"{art}.diag.L{i}.candidates"].astype(bool),
                              ref_arrays[f"{ref_layer}.candidates"])
            ref_eng = f"{prefix}.engram{i}"
            if f"{ref_eng}.hash_ids" in ref_arrays:
                comp.discrete("engram.hash_ids", where_base | {"layer": i},
                              outs[f"{art}.diag.L{i}.engram_hash"],
                              ref_arrays[f"{ref_eng}.hash_ids"])
                comp.float("engram.gate", where_base | {"layer": i},
                           outs[f"{art}.diag.L{i}.engram_gate"],
                           ref_arrays[f"{ref_eng}.gate"])
        # ---- logits / epoch boundary -----------------------------------------
        if artifact_meta["has_head"]:
            comp.float("logits", where_base, outs[f"{art}.logits"],
                       ref_arrays[f"{prefix}.logits"])
            actual_token = int(np.argmax(outs[f"{art}.logits"][0, -1]))
            comp.discrete("token.argmax", where_base,
                          np.array([actual_token]),
                          np.array([int(step["next_token"])]))
        if artifact_meta["has_embed"]:
            comp.float("epoch.h", where_base | {"layer": 3},
                       outs[f"{art}.epoch_output.h"],
                       ref_arrays[f"{prefix}.boundary.h"])
            comp.float("epoch.pre_mix", where_base | {"layer": 3},
                       outs[f"{art}.epoch_output.pre_mix"],
                       ref_arrays[f"{prefix}.boundary.pre_mix"])
        if collect_epoch is not None and not artifact_meta["has_embed"]:
            pass
        if collect_epoch is not None:
            collect_epoch[k] = {
                "h": outs[f"{art}.epoch_output.h"],
                "pre_mix": outs[f"{art}.epoch_output.pre_mix"],
            }
        # ---- state successors ------------------------------------------------
        next_states = {}
        for slot in artifact_meta["state_slots"]:
            name = slot["name"]
            succ = slot["successor"]
            actual = outs[succ]
            if slot["kind"] == "engram_tail":
                comp.discrete("state.engram_tail", where_base, actual,
                              ref_arrays[f"{prefix}.engram_tail"])
                next_states[name] = actual
                continue
            i = slot["layer"]
            ref_state = f"{prefix}.state{i}.{slot['kind']}"
            if slot["kind"] == "compress_len":
                comp.discrete("state.compress_len", where_base | {"layer": i},
                              actual, np.asarray(ref_arrays[ref_state]).reshape(-1))
                next_states[name] = actual
                continue
            if slot["kind"] == "window_cursor":
                comp.discrete("state.window_cursor", where_base | {"layer": i},
                              actual, np.asarray(ref_arrays[ref_state]).reshape(-1))
                next_states[name] = actual
                continue
            reference = ref_arrays[ref_state]
            if slot["compare"]["mode"] == "full":
                comp.float(f"state.{slot['kind']}", where_base | {"layer": i},
                           actual, reference)
            else:
                rows = state_valid_region(slot, outs, facts)
                comp.float(f"state.{slot['kind']}", where_base | {"layer": i},
                           actual[:, :rows, :], reference[:, :rows, :])
            next_states[name] = actual
        states = next_states
        comp.note_step(art)
    return epoch_outputs


def run_tie_probe(comp, facts, generated) -> dict:
    spec = facts["expected"]["tie_probe"]
    path = generated / spec["file"]
    so = ort.SessionOptions()
    so.intra_op_num_threads = 1
    so.inter_op_num_threads = 1
    sess = ort.InferenceSession(str(path), sess_options=so,
                                providers=["CPUExecutionProvider"])
    x = np.asarray(spec["input"], np.float32)
    choice = int(sess.run(None, {"x": x})[0])
    numpy_choice = int(np.argmax(x))
    all_tie = np.asarray(spec["all_tie_input"], np.float32)
    tie_choice = int(sess.run(None, {"x": all_tie})[0])
    numpy_tie = int(np.argmax(all_tie))
    ok = (choice == spec["expected_choice"] == numpy_choice
          and tie_choice == spec["all_tie_expected_choice"] == numpy_tie)
    if not ok:
        comp._record_mismatch({"artifact": "tie_probe", "case": "tie", "step": None,
                               "kind": "tie_rule"},
                              f"ORT choice={choice} numpy={numpy_choice} expected="
                              f"{spec['expected_choice']}; all-tie ORT={tie_choice} "
                              f"numpy={numpy_tie} expected="
                              f"{spec['all_tie_expected_choice']}")
    comp.int_counts["tie_probe"] = comp.int_counts.get("tie_probe", 0) + 2
    return {"typical_tie": {"ORT": choice, "numpy": numpy_choice,
                            "expected": spec["expected_choice"]},
            "all_tie": {"ORT": tie_choice, "numpy": numpy_tie,
                        "expected": spec["all_tie_expected_choice"]},
            "ok": ok}


def run_state_swap_control(comp, facts, artifact_meta, case, ref_arrays, ref_meta,
                           session) -> dict:
    """Swap two same-shaped window_kv states and prove the comparison rejects it."""
    art = artifact_meta["id"]
    slots = [slot for slot in artifact_meta["state_slots"]
             if slot["kind"] == "window_kv" and slot["layer"] in
             (artifact_meta["layers"][0], artifact_meta["layers"][0] + 1)]
    if len(slots) < 2:
        return {"ok": False, "detail": "no two same-shaped window states"}
    states = initial_states(artifact_meta, facts)
    # reach the first decode step so the ring holds distinct values
    ref_steps = ref_meta["steps"]
    for step in ref_steps[:2]:
        k = int(step["step"])
        feed = build_feed(artifact_meta, facts, states, step["input_ids"], {}, len(step["input_ids"]))
        out = session.run(None, feed)
        outs = dict(zip([o.name for o in session.get_outputs()], out))
        states = {slot["name"]: outs[slot["successor"]]
                  for slot in artifact_meta["state_slots"]}
    step = ref_steps[2]
    k = int(step["step"])
    feed = build_feed(artifact_meta, facts, states, step["input_ids"], {}, len(step["input_ids"]))
    swapped = dict(feed)
    a, b = slots[0]["name"], slots[1]["name"]
    swapped[a], swapped[b] = feed[b], feed[a]
    try:
        out_swapped = session.run(None, swapped)
    except Exception as exc:  # ONNX type/shape checks may reject immediately
        comp.int_counts["state_swap_control"] = comp.int_counts.get(
            "state_swap_control", 0) + 1
        return {"ok": True, "detail": f"runtime rejected swapped states: {exc}"}
    outs_swapped = dict(zip([o.name for o in session.get_outputs()], out_swapped))
    ref_h = ref_arrays[f"{case}.step{k}.layer{artifact_meta['layers'][0]}.h_out"]
    got = outs_swapped[f"{art}.diag.L{artifact_meta['layers'][0]}.h_out"]
    err = float(np.max(np.abs(got - ref_h)))
    detected = err > (comp.atol + comp.rtol * float(np.max(np.abs(ref_h))))
    comp.int_counts["state_swap_control"] = comp.int_counts.get(
        "state_swap_control", 0) + 1
    if not detected:
        comp._record_mismatch({"artifact": art, "case": case, "step": k,
                              "kind": "state_swap_control"},
                              "swapped same-shape state pair was not detected")
    return {"ok": detected, "max_abs_diff_after_swap": err}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generated", type=Path, default=DEFAULT_GENERATED)
    parser.add_argument("--no-rebuild", action="store_true",
                        help="reuse existing generated artifacts")
    parser.add_argument("--parallel", choices=("none", "tp", "ep", "tp-ep"), default="none",
                        help="generate and check the requested physical rank graph")
    parser.add_argument("--report", type=Path, default=None)
    args = parser.parse_args(argv)
    generated = args.generated
    py = sys.executable

    if not args.no_rebuild:
        gen_cmd = [py, str(HERE / "generate_deepseek_v41_toy.py"), "--out", str(generated),
                   "--parallel", args.parallel]
        print("$ " + " ".join(gen_cmd))
        printed = subprocess.run(gen_cmd, cwd=str(HERE), capture_output=True, text=True)
        if printed.returncode != 0:
            print(printed.stdout)
            print(printed.stderr, file=sys.stderr)
            return 2
        gen_json = json.loads(printed.stdout)
        print("generator: ok  artifacts=" +
              ", ".join(f"{k}:{v['file_sha256'][:12]}" for k, v in
                        sorted(gen_json["artifacts"].items())))
        ref_cmd = [py, str(HERE / "eager_reference.py"), "--generated", str(generated)]
        print("$ " + " ".join(ref_cmd))
        ref_run = subprocess.run(ref_cmd, cwd=str(HERE), capture_output=True, text=True)
        if ref_run.returncode != 0:
            print(ref_run.stdout)
            print(ref_run.stderr, file=sys.stderr)
            return 2
        ref_json = json.loads(ref_run.stdout)
        print("reference: ok  main_tokens=" + str(ref_json["main_tokens"]) +
              " short_tokens=" + str(ref_json["short_tokens"]))

    facts = json.loads((generated / "facts.json").read_text())
    ref_expected = json.loads((generated / "reference_expected.json").read_text())
    ref_arrays = dict(np.load(generated / "reference.npz"))
    manifest = json.loads((generated / "manifest.json").read_text())
    if manifest["files"].get("facts.json") != sha256_file(generated / "facts.json"):
        print("ERROR: facts.json does not match manifest.json", file=sys.stderr)
        return 2
    if manifest["files"].get("weights.npz") != sha256_file(generated / "weights.npz"):
        print("ERROR: weights.npz does not match manifest.json", file=sys.stderr)
        return 2

    atol = float(facts["compare"]["atol"])
    rtol = float(facts["compare"]["rtol"])
    comp = Comparison(atol, rtol)
    digests = {}
    for art, meta in facts["artifacts"].items():
        path = generated / meta["file"]
        model = onnx.load(str(path))
        digests[art] = {
            "file": meta["file"],
            "file_sha256": sha256_file(path),
            "initializer_sha256": initializer_digest(model),
        }
        expected = facts["artifact_digests"][art]
        if (digests[art]["file_sha256"] != expected["file_sha256"]
                or digests[art]["initializer_sha256"] != expected["initializer_sha256"]):
            comp._record_mismatch({"artifact": art, "case": None, "step": None,
                                   "kind": "digest"},
                                  "ONNX digest does not match facts.json")

    sessions = {}
    for art in ARTIFACT_ORDER:
        path = generated / facts["artifacts"][art]["file"]
        so = ort.SessionOptions()
        so.intra_op_num_threads = 1
        so.inter_op_num_threads = 1
        so.execution_mode = ort.ExecutionMode.ORT_SEQUENTIAL
        so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
        sessions[art] = ort.InferenceSession(str(path), sess_options=so,
                                             providers=["CPUExecutionProvider"])

    # structural expectations frozen in facts.json
    for case in ENGINEERED_CASES:
        expected = facts["expected"][case]
        got = ref_expected["cases"][case]
        if len(got["tokens"]) != expected["num_outputs"]:
            comp._record_mismatch({"artifact": "reference", "case": case, "step": None,
                                   "kind": "expected.outputs"},
                                  f"got {len(got['tokens'])} tokens, expected "
                                  f"{expected['num_outputs']}")
        if int(facts["tokens"]["eos_token_id"]) in got["tokens"]:
            comp._record_mismatch({"artifact": "reference", "case": case, "step": None,
                                   "kind": "expected.stop_policy"},
                                  "EOS produced inside the frozen fixture path")
        comp.discrete("expected.engram_tail",
                      {"artifact": "reference", "case": case, "step": 0},
                      np.asarray(ref_arrays[f"{case}.step0.engram_tail"]).reshape(-1),
                      np.asarray(expected["engram_tail_after_prefill"], np.int64))
        for step in expected["steps"]:
            k = str(step["step"])
            cursor = int(got["steps"][int(k)]["step"])
            if cursor != step["step"]:
                comp._record_mismatch({"artifact": "reference", "case": case,
                                       "step": step["step"],
                                       "kind": "expected.step_index"},
                                      f"step index mismatch {cursor} != {step['step']}")
            for layer, layer_exp in step["layers"].items():
                got_len = ref_arrays.get(f"{case}.step{step['step']}.layer{layer}."
                                         f"compress_len")
                if got_len is None:
                    continue
                comp.discrete("expected.compress_len",
                              {"artifact": "reference", "case": case,
                               "step": step["step"], "layer": int(layer)},
                              np.asarray(got_len).reshape(-1),
                              np.asarray([layer_exp["compress_len_after"]]))

    # role split: role0 produces the mHC epoch tensors that role1 consumes
    for case in ENGINEERED_CASES:
        ref_meta = ref_expected["cases"][case]
        epoch_feeds = {}
        compare_artifact(comp, facts, facts["artifacts"]["role0"], case, ref_arrays,
                         ref_meta, epoch_feeds, sessions["role0"],
                         collect_epoch=epoch_feeds)
        compare_artifact(comp, facts, facts["artifacts"]["role1"], case, ref_arrays,
                         ref_meta, epoch_feeds, sessions["role1"])
        compare_artifact(comp, facts, facts["artifacts"]["full"], case, ref_arrays,
                         ref_meta, epoch_feeds, sessions["full"])

    tie_result = run_tie_probe(comp, facts, generated)
    swap_result = run_state_swap_control(comp, facts, facts["artifacts"]["role0"],
                                         "main", ref_arrays,
                                         ref_expected["cases"]["main"],
                                         sessions["role0"])

    # ------------------------------------------------------------------ report
    ok = (not comp.mismatches and not comp.discrete_mismatches)
    coverage = {}
    for kind, count in sorted({**comp.float_counts, **comp.int_counts}.items()):
        coverage[kind] = {"elements": int(count)}
    per_artifact_steps = dict(comp.steps)
    report = {
        "ok": ok,
        "atol": atol,
        "rtol": rtol,
        "token_stream": {case: ref_expected["cases"][case]["tokens"]
                         for case in ENGINEERED_CASES},
        "steps_per_artifact": per_artifact_steps,
        "graph_digests": digests,
        "weights_sha256": sha256_file(generated / "weights.npz"),
        "reference_npz_sha256": sha256_file(generated / "reference.npz"),
        "element_counts": coverage,
        "total_compared_elements": int(sum(c["elements"] for c in coverage.values())),
        "float_max_abs_error": {k: v for k, v in sorted(comp.float_max_abs.items())},
        "float_max_excess_over_tolerance": {
            k: v for k, v in sorted(comp.float_max_excess.items())},
        "discrete_mismatches": comp.discrete_mismatches,
        "mismatches": comp.mismatches,
        "negative_controls": {"tie_rule": tie_result,
                              "state_swap": swap_result},
        "first_failure_boundary": (comp.mismatches[0] if comp.mismatches else None),
        "coverage_by_step": {" / ".join([str(a), str(k)]): int(v)
                             for (a, k), v in sorted(comp.step_elements.items())},
        "coverage_by_layer": {" / ".join([str(a), str(k)]): int(v)
                              for (a, k), v in sorted(comp.layer_elements.items())},
        "coverage_by_artifact_kind": {" / ".join([str(a), str(k)]): int(v)
                                      for (a, k), v in sorted(comp.kind_elements.items())},
    }
    report_path = args.report or (generated / "check_report.json")
    report_path.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")

    print()
    print("=" * 78)
    print("graph digests")
    for art, info in digests.items():
        print(f"  {art:5s} {info['file']:32s} file={info['file_sha256'][:16]} "
              f"initializers={info['initializer_sha256'][:16]}")
    print(f"  weights.npz sha256={report['weights_sha256'][:16]}  "
          f"reference.npz sha256={report['reference_npz_sha256'][:16]}")
    print("=" * 78)
    print("comparison coverage (elements compared, exact for discrete kinds)")
    kinds = sorted(coverage, key=lambda k: (-coverage[k]["elements"], k))
    for kind in kinds:
        print(f"  {kind:28s} {coverage[kind]['elements']:8d}")
    print(f"  {'TOTAL':28s} {report['total_compared_elements']:8d}")
    print("=" * 78)
    print("coverage by layer (elements compared, all artifacts/cases/steps)")
    for art in ARTIFACT_ORDER:
        layers = sorted({layer for (a, layer) in comp.layer_elements if a == art})
        cells = []
        for layer in layers:
            cells.append(f"L{layer}={comp.layer_elements[(art, layer)]}")
        print(f"  {art:6s} " + "  ".join(cells))
    print("coverage by step (elements compared, all artifacts/layers/tensors)")
    for art in ARTIFACT_ORDER:
        steps = sorted({step for (a, step) in comp.step_elements if a == art})
        cells = []
        for step in steps:
            cells.append(f"s{step}={comp.step_elements[(art, step)]}")
        print(f"  {art:6s} " + "  ".join(cells))
    print("=" * 78)
    print("float error summary  (max |a-r|, max excess over atol+rtol*|r|)")
    for kind in sorted(comp.float_max_abs):
        print(f"  {kind:28s} max_abs={comp.float_max_abs[kind]:.3e} "
              f"max_excess={comp.float_max_excess[kind]:.3e}")
    print("=" * 78)
    print("steps run per artifact:", per_artifact_steps)
    print("tokens:", {case: ref_expected["cases"][case]["tokens"]
                      for case in ENGINEERED_CASES})
    print("negative controls:", json.dumps(report["negative_controls"], default=str))
    if comp.mismatches:
        print("=" * 78)
        print("FIRST FAILURE BOUNDARY:")
        for item in comp.mismatches[:5]:
            print(" ", json.dumps(item, default=str))
    print("=" * 78)
    print("RESULT:", "PASS" if ok else "FAIL")
    print("report:", report_path)
    if not ok:
        return 1
    # The C++ whole-region test consumes this independent oracle; export it only
    # after the ORT comparison passed so a broken reference can never be
    # published to the native side.
    export_cmd = [sys.executable, str(HERE / "export_cpp_reference.py"),
                  "--generated", str(generated)]
    print("$ " + " ".join(export_cmd))
    exported = subprocess.run(export_cmd, cwd=str(HERE), capture_output=True, text=True)
    print(exported.stdout, end="")
    if exported.returncode != 0:
        print(exported.stderr, file=sys.stderr)
        print("ERROR: C++ reference export failed", file=sys.stderr)
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main())
