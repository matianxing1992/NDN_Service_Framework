#!/usr/bin/env python3
"""Spec 283: plan Qwen3-4B INT4 partition and placement experiments.

The default phase only validates the sealed asset identity, enumerates the
pre-registered layout candidates and writes a plan.  Cluster execution and
network qualification are separate phases so a malformed plan cannot start a
large experiment.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))

import model_assets


PLAN_SCHEMA = "ndnsf-spec283-plan-v1"
CELL_SCHEMA = "ndnsf-spec283-cell-v1"
ASSET_SCHEMA = "ndnsf-spec283-asset-identity-v1"
WORKLOAD = dict(inputTokens=64, maxNewTokens=64)
NETWORK_CONDITIONS = tuple(
    dict(delayMs=delay, bandwidthMbps=bandwidth, lossPercent=loss)
    for delay in (1, 10, 30)
    for bandwidth in (1000, 10)
    for loss in (0, 0.1, 1.0))
TP_LAYOUTS = (
    ("tp2-1-1", (1, 1)),
    ("tp2-1-2", (1, 2)),
    ("tp2-1-3", (1, 3)),
    ("tp3-1-1-1", (1, 1, 1)),
    ("tp3-1-2-1", (1, 2, 1)),
    ("tp3-1-3-1", (1, 3, 1)),
    ("tp3-1-1-2", (1, 1, 2)),
    ("tp3-3-3-2", (3, 3, 2)),
    ("tp4-1-1-1-1", (1, 1, 1, 1)),
    ("tp4-1-1-1-2", (1, 1, 1, 2)),
)
PP2_LAYERS = 36
PP3_SEEDS = ((12, 12, 12), (1, 17, 18), (1, 1, 34))
PP4_SEEDS = ((9, 9, 9, 9), (1, 1, 1, 33), (1, 11, 12, 12))
MAX_LAYOUTS = 71


class PlanError(ValueError):
    pass


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def digest(value, prefix="sha256:"):
    return prefix + hashlib.sha256(canonical(value).encode()).hexdigest()


def _layout(layout_id, kind, provider_count, **extra):
    row = dict(id=layout_id, kind=kind, providerCount=provider_count, **extra)
    row["cellId"] = digest(dict(schema=CELL_SCHEMA, layout=row, workload=WORKLOAD))
    return row


def build_layouts():
    layouts = []
    for layout_id, weights in TP_LAYOUTS:
        layouts.append(_layout(layout_id, "tp", len(weights), tensorRankWeights=list(weights)))
    for cut in range(1, PP2_LAYERS):
        layouts.append(_layout("pp2-cut-%02d" % cut, "pp", 2, layerCuts=[cut]))
    def append_pp(prefix, stage_count, seeds, group_cap):
        group = []
        for seed in seeds:
            group.append(_layout(prefix + "-seed-" + "-".join(map(str, seed)), "pp",
                                 stage_count, layerCuts=list(seed), seed=True))
        # Move one layer from one boundary to its neighbour, preserving the
        # total layer count. The pre-registered group cap is enforced while
        # adding these boundary moves.
        for seed in seeds:
            for boundary in range(1, len(seed)):
                for delta in (-1, 1):
                    if len(group) >= group_cap:
                        break
                    cuts = list(seed)
                    cuts[boundary] += delta
                    cuts[boundary - 1] -= delta
                    if all(cut > 0 for cut in cuts) and sum(cuts) == PP2_LAYERS:
                        group.append(_layout(
                            prefix + "-" + "-".join(map(str, cuts)), "pp",
                            stage_count, layerCuts=cuts))
        layouts.extend(group)

    append_pp("pp3", 3, PP3_SEEDS, 11)
    append_pp("pp4", 4, PP4_SEEDS, 15)
    # The pre-registered cap is part of the plan; do not grow it silently when a
    # seed move happens to produce an extra legal tuple.
    if len(layouts) > MAX_LAYOUTS:
        raise PlanError("SPEC283_LAYOUT_CAP_EXCEEDED: %d" % len(layouts))
    ids = [row["id"] for row in layouts]
    if len(ids) != len(set(ids)):
        raise PlanError("SPEC283_DUPLICATE_LAYOUT")
    return layouts


def asset_identity(asset_manifest, recipe_file):
    recipe_file = Path(recipe_file)
    manifest_path = Path(asset_manifest)
    if not recipe_file.is_absolute() or not manifest_path.is_absolute():
        raise PlanError("SPEC283_ASSET_PATH_NOT_ABSOLUTE")
    recipe = model_assets.read_json(recipe_file)
    try:
        assets = model_assets.validate_manifest(manifest_path, recipe)
    except (ValueError, OSError) as error:
        raise PlanError("SPEC283_ASSET_REJECTED: " + str(error)) from error
    manifest_digest = "sha256:" + model_assets.file_digest(manifest_path)
    model = recipe.get("modelContract")
    if not isinstance(model, dict):
        raise PlanError("SPEC283_MODEL_CONTRACT_MISSING")
    files = {}
    for role, path in assets.items():
        files[role] = dict(path=str(path), bytes=path.stat().st_size,
                           sha256="sha256:" + model_assets.file_digest(path))
    return dict(schema=ASSET_SCHEMA, assetManifest=manifest_digest,
                recipe=dict(path=str(recipe_file), bytes=recipe_file.stat().st_size,
                            sha256="sha256:" + model_assets.file_digest(recipe_file)),
                assetId=recipe["assetId"], repository=recipe["repository"],
                revision=recipe["revision"], modelContract=model, files=files)


def validate_reference(reference, *, prompt_tokens, output_tokens):
    """Reject a reference that cannot independently bound the frozen workload."""
    if not isinstance(reference, dict):
        raise PlanError("SPEC283_REFERENCE_OBJECT_REQUIRED")
    prompt = reference.get("promptTokenIds")
    tokens = reference.get("tokenIds")
    if not isinstance(prompt, list) or not isinstance(tokens, list):
        raise PlanError("SPEC283_REFERENCE_TOKEN_ARRAYS_REQUIRED")
    if not prompt or len(prompt) != prompt_tokens:
        raise PlanError("SPEC283_REFERENCE_PROMPT_LENGTH_MISMATCH")
    if not tokens or len(tokens) != output_tokens:
        raise PlanError("SPEC283_REFERENCE_OUTPUT_LENGTH_MISMATCH")
    if any(type(token) is not int or token < 0 for token in prompt + tokens):
        raise PlanError("SPEC283_REFERENCE_TOKEN_INVALID")
    max_new = reference.get("maxNewTokens")
    if type(max_new) is not int or max_new < output_tokens:
        raise PlanError("SPEC283_REFERENCE_MAX_NEW_TOKENS_INVALID")
    state = reference.get("state")
    if state is not None:
        if not isinstance(state, list) or len(state) != output_tokens:
            raise PlanError("SPEC283_REFERENCE_STATE_LENGTH_MISMATCH")
        for row in state:
            if not isinstance(row, dict) or not row:
                raise PlanError("SPEC283_REFERENCE_STATE_INVALID")
    return reference


def build_plan(args):
    identity = asset_identity(args.asset_manifest, args.recipe_file)
    layouts = build_layouts()
    reference = None
    if args.reference is not None:
        reference = validate_reference(
            json.loads(Path(args.reference).read_text()),
            prompt_tokens=WORKLOAD["inputTokens"],
            output_tokens=WORKLOAD["maxNewTokens"])
    devices = json.loads(Path(args.devices).read_text()) if args.devices else None
    plan = dict(
        schema=PLAN_SCHEMA,
        phase="plan",
        seed=args.seed,
        assetIdentity=identity,
        workload=WORKLOAD,
        networkConditions=[dict(row, id="net-%dms-%dmbps-%gloss" %
                                (row["delayMs"], row["bandwidthMbps"], row["lossPercent"]))
                           for row in NETWORK_CONDITIONS],
        layouts=layouts,
        devices=devices,
        reference=reference,
        notes="Plan only. No cluster, model preparation or network command is run.")
    plan["planDigest"] = digest(plan)
    return plan


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phase", default="plan",
                        choices=("plan", "qualify", "screen", "network", "confirm"))
    parser.add_argument("--asset-manifest", required=True, type=Path)
    parser.add_argument("--recipe-file", required=True, type=Path)
    parser.add_argument("--install-prefix", type=Path)
    parser.add_argument("--model-cache-dir", type=Path)
    parser.add_argument("--results-dir", required=True, type=Path)
    parser.add_argument("--work-root", type=Path)
    parser.add_argument("--budget-seconds", type=int)
    parser.add_argument("--seed", type=int, default=283)
    parser.add_argument("--reference", type=Path)
    parser.add_argument("--devices", type=Path)
    parser.add_argument("--apply", action="store_true",
                        help="write the plan; the default is a dry-run")
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_args(argv)
    try:
        plan = build_plan(args)
        if args.phase != "plan":
            raise PlanError("SPEC283_PHASE_NOT_IMPLEMENTED: " + args.phase)
        if not args.apply:
            print(canonical(dict(schema=PLAN_SCHEMA, dryRun=True,
                                 layouts=len(plan["layouts"]),
                                 networks=len(plan["networkConditions"]),
                                 planDigest=plan["planDigest"])))
            return 0
        results = args.results_dir
        if not results.is_absolute():
            raise PlanError("SPEC283_RESULTS_DIR_NOT_ABSOLUTE")
        results.mkdir(parents=True, exist_ok=True)
        target = results / "plan.json"
        if target.exists():
            raise PlanError("SPEC283_PLAN_EXISTS")
        target.write_text(json.dumps(plan, indent=2, sort_keys=True) + "\n")
        print(canonical(dict(schema=PLAN_SCHEMA, path=str(target),
                             layouts=len(plan["layouts"]),
                             networks=len(plan["networkConditions"]),
                             planDigest=plan["planDigest"])))
        return 0
    except (PlanError, ValueError, OSError, json.JSONDecodeError) as error:
        print("SPEC283_PLAN_REJECTED: " + str(error), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
