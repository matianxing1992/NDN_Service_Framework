"""Spec 283 plan-only contract: sealed asset identity and fixed layout matrix."""
import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "Experiments"))
SPEC = importlib.util.spec_from_file_location(
    "spec283_plan", ROOT / "Experiments/run-spec283-qwen-4b-partitions.py")
plan = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(plan)


def _write(path, payload):
    path.write_bytes(payload)
    return dict(path=path.name, bytes=len(payload), sha256=hashlib.sha256(payload).hexdigest())


def _toy_package(root):
    graph = _write(root / "graph.onnx", b"graph")
    weights = _write(root / "weights.bin", b"weights")
    tokenizer = _write(root / "tokenizer.json", b"{}")
    recipe = dict(assetId="toy", recipeVersion=1, repository="toy/repo", revision="rev",
                  license={"identifier": "Apache-2.0"}, toolVersions={"python": "3"},
                  transforms=[], modelContract={"layers": 2, "quantization": "weight_only_int4"},
                  files={"canonicalGraph": graph, "canonicalWeights": weights,
                         "tokenizer": tokenizer})
    recipe_file = root / "recipe.json"
    recipe_file.write_text(json.dumps(recipe, sort_keys=True, separators=(",", ":")))
    manifest = plan.model_assets.sealed_manifest(recipe)
    manifest_file = root / "asset-manifest.json"
    manifest_file.write_text(json.dumps(manifest, sort_keys=True, separators=(",", ":")))
    return manifest_file, recipe_file


def test_layout_matrix_is_frozen_and_unique():
    layouts = plan.build_layouts()
    assert len(layouts) == 71
    assert len({row["id"] for row in layouts}) == 71
    assert sum(row["kind"] == "tp" for row in layouts) == 10
    assert sum(row["id"].startswith("pp2-") for row in layouts) == 35
    assert sum(row["id"].startswith("pp3-") for row in layouts) == 11
    assert sum(row["id"].startswith("pp4-") for row in layouts) == 15
    assert len(plan.NETWORK_CONDITIONS) == 18
    assert len({row["id"] for row in layouts}) == len(layouts)


def test_sealed_asset_identity_and_corruption_rejection():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        manifest, recipe = _toy_package(root)
        identity = plan.asset_identity(manifest, recipe)
        assert identity["assetId"] == "toy"
        assert identity["modelContract"]["layers"] == 2
        assert set(identity["files"]) == {"canonicalGraph", "canonicalWeights", "tokenizer"}
        (root / "weights.bin").write_bytes(b"tampered")
        with pytest.raises(plan.PlanError, match="SPEC283_ASSET_REJECTED"):
            plan.asset_identity(manifest, recipe)


def test_reference_requires_exact_prompt_output_and_state_lengths():
    good = dict(promptTokenIds=[1, 2], tokenIds=[3, 4, 5], maxNewTokens=3,
                state=[{"past.0.key": "sha256:" + "a" * 64}] * 3)
    assert plan.validate_reference(good, prompt_tokens=2, output_tokens=3) is good
    with pytest.raises(plan.PlanError, match="OUTPUT_LENGTH"):
        plan.validate_reference(dict(good, tokenIds=[3, 4]),
                                prompt_tokens=2, output_tokens=3)
    with pytest.raises(plan.PlanError, match="STATE_LENGTH"):
        plan.validate_reference(dict(good, state=[{}] * 2), prompt_tokens=2, output_tokens=3)
    with pytest.raises(plan.PlanError, match="PROMPT_LENGTH"):
        plan.validate_reference(dict(good, promptTokenIds=[1]),
                                prompt_tokens=2, output_tokens=3)
