#!/usr/bin/env python3
"""Spec 295 Qwen3-0.6B MiniNDN Tier B suite runner.

Runs the 132-scenario / 600-boot Tier B manifest produced by
``Experiments/generate_qwen06b_spec295_dataset.py`` against an installed
native prefix + MiniNDN, or plans it offline with ``--dry-run``.

Modes
-----
``--dry-run``
    Validate the manifest, expand every run (scenario x strategy x repeat plus
    the 50 S9 ablation runs), build each per-run local profile in memory
    (structure-validated, no MiniNDN launch, no files written except
    ``<output>/plan.json``), print a plan summary, exit 0.  Does not require
    root, prefix, asset manifest or calibration-v2 (a missing calibration-v2 is
    noted and the v1 fixture bytes are used only as a structural stand-in).

real run (no ``--dry-run``, no ``--deployment``)
    Requires root, an installed prefix with ``bin/ndnsf-di`` and
    ``bin/multiturn-oracle``, the sealed Qwen3-0.6B INT4 asset manifest, the
    hosted model cache, and a measured ``calibration-v2.json`` (a PLACEHOLDER
    artifact is refused).  For each expanded run:
      1. builds ``<profile-dir>/<run_id>/profile.json`` + artifacts (recipe,
         catalog, generation options, topology, calibration, egress);
      2. runs ``Experiments/prepare-native-deployment.py --local-profile-file
         ... --offline`` into a fresh per-attempt work root;
      3. patches ``storage.cache_root`` to a per-attempt shared cache;
      4. runs ``<prefix>/bin/ndnsf-di cluster check`` then
         ``cluster up --config ... --timeout 3600 --timing``;
      5. runs ``<prefix>/bin/multiturn-oracle --deployment-state <state>
         --require-multi-token --model-reference``;
      6. extracts cost_ms/planning_ms/decisions/assertion counts and writes
         ``<output>/<suite>/<run_id>/attempt-N/result.json`` plus a per-run
         aggregate ``result.json``; cleans the work root after evidence copy.
    ``--resume`` skips runs whose aggregate result.json already records
    COMPLETE or FAILED.

``--deployment PATH``
    Single explicit deployment mode: run cluster check/up/oracle against PATH
    and record the result without profile generation.  Requires ``--suite``
    and either ``--scenario-id ID`` or ``--all``.

--workers is limited to 1 (serial) for this suite.  No MiniNDN launch happens
in ``--dry-run`` or in the self-check; real execution belongs to the lead.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SCHEMA_PLAN = "ndnsf-spec295-suite-plan-v1"
SCHEMA_RESULT = "ndnsf-spec295-run-result-v1"
DATASET_DIR = REPO / "Experiments" / "fixtures" / "spec295-dataset"
DEFAULT_MANIFEST = DATASET_DIR / "tier-b-minindn-manifest.json"
DEFAULT_OUTPUT = Path("/var/lib/ndnsf-di/spec295-results")
DEFAULT_WORK_ROOT = Path("/var/lib/ndnsf-di/spec295-work")
DEFAULT_PROFILE_DIR = DATASET_DIR / "profiles"
DEFAULT_CACHE_BASE = Path("/var/lib/ndnsf-di/spec295-caches")
DEFAULT_PREFIX = Path("/usr/local")
DEFAULT_ASSET_MANIFEST = Path("/home/tma1/NDN/models/qwen3-0.6b-int4-v1/asset-manifest.json")
DEFAULT_MODEL_CACHE = Path("/home/tma1/.cache/ndnsf-di/models")
BASE_PROFILE_PATH = REPO / "Experiments" / "profiles" / "qwen06b-tp-cpu.json"
BASE_PP_PROFILE_PATH = REPO / "Experiments" / "profiles" / "qwen06b-pp-cpu.json"
FULL_CATALOG_PATH = REPO / "Experiments" / "fixtures" / "native-deployment" / "qwen06b-full-catalog.json"
GENERATION_OPTIONS_PATH = (
    REPO / "Experiments" / "fixtures" / "native-deployment" / "qwen06b-generation-options.json"
)
RECIPE_PATH = REPO / "Experiments" / "recipes" / "qwen3-0.6b-int4.json"
CALIBRATION_V2_PATH = DATASET_DIR / "calibration-v2.json"
CALIBRATION_V1_PATH = DATASET_DIR / "calibration-v1.json"
QWEN06B_TOTAL_LAYERS = 28
QWEN06B_MAX_INPUT_TOKENS = 256
QWEN06B_MAX_CONTEXT_TOKENS = 1024
FULL_MAX_ASSEMBLED_BYTES = 3392676128
LEGACY_PP_MAX_ASSEMBLED_BYTES = 1088 * (1 << 20)
MIB = 1 << 20

# Qwen3-0.6B INT4 constants for the Spec 295 adaptive splitter's whole-model
# layer resource profile.  The KV rate is derived from the sealed full catalog:
# resources_by_role[role].kv_bytes = 134,217,728 B at the calibrated reference
# context of 1,024 tokens -> 131,072 B/token.  weight_bytes is the per-layer
# assembly budget constant used by the joint coordinator (documented here, not
# derived from the catalog's per-role 1 GiB ceiling); embedding_bytes and the
# activation/workspace/transient terms are the fixed Qwen3-0.6B INT4 host
# working-set constants for the maintained CPU experiment.
QWEN06B_LAYER_RESOURCE_PROFILE = {
    "layers": QWEN06B_TOTAL_LAYERS,
    "hidden": 1024,
    "vocab": 151936,
    "weight_bytes": 9839616 * QWEN06B_TOTAL_LAYERS,
    "embedding_bytes": 622329856,
    "kv_bytes_per_token": 131072,
    "activation_bytes": 8388608,
    "workspace_bytes": 12582912,
    "transient_bytes": 8388608,
}

# Fixed layout definitions.  ``single`` = one 28-layer role; ``pp-equal`` =
# 14/14; ``pp-3-equal`` = 9/10/9; ``tp-2-sym`` = one 28-layer role with tensor
# degree 2 (two ranks, weights 1:1); ``tp-2-asym`` = same stage with rank
# weights 1:2 (the coordinator's asymmetric 1:2 skeleton); ``adaptive-joint``
# is the whole-model catalog with the adaptive splitter enabled.
LAYOUTS = {
    "single": {"layer_counts": [28], "tensor_degrees": [1], "roles": 1},
    "pp-offset": {"layer_counts": [10, 18], "tensor_degrees": [1, 1], "roles": 2},
    "pp-equal": {"layer_counts": [14, 14], "tensor_degrees": [1, 1], "roles": 2},
    "pp-3-equal": {"layer_counts": [9, 10, 9], "tensor_degrees": [1, 1, 1], "roles": 3},
    "tp-2-sym": {"layer_counts": [28], "tensor_degrees": [2], "roles": 2},
    "tp-2-asym": {"layer_counts": [28], "tensor_degrees": [2], "roles": 2},
    "tp-4-sym": {"layer_counts": [28], "tensor_degrees": [4], "roles": 4},
    "hybrid-2-1": {"layer_counts": [14, 14], "tensor_degrees": [2, 1], "roles": 3},
    "adaptive-joint": {"layer_counts": [28], "tensor_degrees": [1], "roles": 1},
}
STRATEGY_LAYOUT = {
    "spec295-joint": "adaptive-joint",
    "single": "single",
    "pp-equal": "pp-equal",
    "pp-offset": "pp-offset",
    "pp-3-equal": "pp-3-equal",
    "tp-2-sym": "tp-2-sym",
    "tp-2-asym": "tp-2-asym",
    "tp-4-sym": "tp-4-sym",
    "v4-legacy": "pp-equal",
}
STRATEGIES = (
    "single",
    "pp-equal",
    "pp-offset",
    "pp-3-equal",
    "tp-2-sym",
    "tp-2-asym",
    "tp-4-sym",
    "v4-legacy",
    "spec295-joint",
)
ALLOWED_SCORE_MODES = ("request-cost", "request-cost-v2", "network-only")
S9_ABLATION_CALIBRATION_V1 = "ablate-cpu-v2"
S9_ABLATION_JOINT_DP = "ablate-joint-dp"
S9_ABLATION_NETWORK = "ablate-network-loss-wire"
S9_ABLATION_COLD = "ablate-cold-capacity"
S9_ABLATION_WARM = "ablate-warm-residency"
ASSERTION_TOKENS = (
    "BASELINE_FALLBACK",
    "QUEUE_WAIT_UNKNOWN",
    "LEASE_BINDING_MISMATCH",
    "PREPARED_ROLE_GRAPH_MISSING",
)
POLICY_PHASES = {
    "adaptive_joint_placement",
    "placement_and_role_validation",
    "candidate_enumeration",
    "candidate_role_copy",
}


# How each S9 ablation override is realised by the runner.  Some override
# targets are deployment inputs (applied to the profile/catalog); provider
# residency, cpu_throttled_ratio and queue_depth are runtime probe facts that
# the local profile cannot declare, so those parts are recorded as
# "runtime-observed" and remain subject to the scenario's actual provider probe.
S9_OVERRIDE_REALIZATION = {
    "ablate-cold-capacity": {
        "applied": [
            "recipe.max_assembled_bytes=1140850688 (catalog recipe override "
            "replaces the full-catalog 3,392,676,128 B ceiling)"
        ],
        "runtime_observed": [],
    },
    "ablate-cpu-v2": {
        "applied": [
            "placement calibration = calibration-v1.json fixture (three-state v2 "
            "and multi-thread buckets removed)"
        ],
        "runtime_observed": [
            "provider cpu_throttled_ratio=0.0 is a cgroup probe fact, not a local "
            "profile field; the scenario's actual throttling is still observed at "
            "runtime and the v1 calibration does not price it"
        ],
    },
    "ablate-network-loss-wire": {
        "applied": [
            "placementScoreMode=request-cost (legacy request-cost instead of "
            "request-cost-v2; VM decision score_mode will report request-cost)"
        ],
        "runtime_observed": [],
    },
    "ablate-joint-dp": {
        "applied": [
            "adaptive=false; layout restricted to single/pp-equal; adaptive-joint "
            "whole-model catalog replaced by the fixed layout catalog"
        ],
        "runtime_observed": [
            "placement.adaptive=false and allowed_layouts=[single, pp-equal]; the "
            "strategy run for each base is the base's static layout (single or "
            "pp-equal)"
        ],
    },
    "ablate-warm-residency": {
        "applied": [
            "expectedTurns=1 (removes the expected_turns amortization horizon used "
            "by the joint coordinator and placement)"
        ],
        "runtime_observed": [
            "provider residency=COLD is a runtime observation backed by the shared "
            "cache state; a fresh per-attempt cache makes all roles COLD, and the "
            "observation snapshot reports the actual tier"
        ],
    },
}


class SuiteError(RuntimeError):
    """Fatal runner/configuration error with an operator-readable message."""


class ProfileError(SuiteError):
    """A built local profile failed the runner's structural validation."""


# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------


def sha256_digest(data: bytes) -> str:
    return "sha256:" + hashlib.sha256(data).hexdigest()


def canonical_json(value) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True)


def artifact(name: str, data: bytes) -> dict:
    return {"path": name, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}


def write_json(path: Path, value) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def load_json(path: Path) -> dict:
    return json.loads(Path(path).read_text(encoding="utf-8"))


def planning_graph_digest(model_name: str, revision: str, precision: str, layer_ranges) -> str:
    """Reproduce NativeQwenLayerSplit::inspectGraph's planning graph identity.

    Mirrors ``Experiments/qwen_catalog_layout.py::planning_graph_digest`` so
    this script stays importable without the helper module.
    """
    layers = layer_ranges[-1][1]
    topo = ["embedding"] + ["layer-%02d" % i for i in range(layers)] + ["final-norm-head"]
    edges = []
    for i in range(1, len(topo)):
        if i == 1:
            edge = "hidden-embedding-to-layer-00"
        elif i == len(topo) - 1:
            edge = "hidden-layer-%d-to-final" % (layers - 1)
        else:
            edge = "hidden-layer-%d-to-%d" % (i - 2, i - 1)
        edges.append(edge)
    value = {
        "model": model_name,
        "revision": revision,
        "precision": precision,
        "decode_mode": "single-token-autoregressive",
        "modality": "text-only",
        "mtp_enabled": False,
        "thinking_mode": "disabled",
        "layer_ranges": [[int(b), int(e)] for b, e in layer_ranges],
        "nodes": topo,
        "edges": edges,
        "legal_cuts": edges,
    }
    return sha256_digest(canonical_json(value).encode("utf-8"))


def derive_layout_catalog(full_catalog: dict, layer_counts: list, tensor_degrees: list) -> dict:
    """Derive a fixed-layout Qwen catalog without launching native binaries.

    Replicates the single-layout output of
    ``DI_NativeRequester --derive-qwen-layouts`` (C++
    ``deriveQwenLayoutCatalog``): roles/layer_ranges/tensor_degrees, per-role
    artifact digests bound to the source and recipe profile, rank artifact
    digests for tensor degrees, state bindings, and the planning graph digest.
    Used for ``--dry-run`` and as a fallback when the prefix binary is not
    available.  Real runs prefer the installed binary (see
    ``derive_layout_catalog_with_prefix``).
    """
    catalog = copy.deepcopy(full_catalog)
    split = catalog["splitter"]
    if split.get("kind") != "QWEN" or split.get("roles") != ["/LLM/Pipeline/Stage/0"]:
        raise SuiteError("full catalog is not a whole-model QWEN catalog")
    full_ranges = split["layer_ranges"]
    layers = full_ranges[-1][1]
    if sum(layer_counts) != layers or len(layer_counts) != len(tensor_degrees):
        raise SuiteError("layout layer counts do not cover the model")
    base_role = split["roles"][0]
    prefix = base_role.rsplit("/", 1)[0] + "/"
    model = catalog["model"]
    recipe = catalog["recipe"]
    base_artifacts = split["artifact_digests_by_role"]
    base_resources = split["resources_by_role"]
    base_weights = split["weight_bytes_by_role"]
    base_inputs = catalog["state_inputs"][base_role]
    base_outputs = catalog["state_outputs"][base_role]

    layout: dict = {"tensor_degrees": list(tensor_degrees)}
    roles = []
    ranges = []
    begin = 0
    for index, (count, degree) in enumerate(zip(layer_counts, tensor_degrees)):
        role = prefix + str(index)
        roles.append(role)
        finish = begin + count
        ranges.append([begin, finish])
        binding = canonical_json(
            [
                model["content_digest"],
                base_artifacts[base_role],
                recipe["artifact_profile_digest"],
                begin,
                finish,
                degree,
            ]
        )
        layout.setdefault("artifact_digests_by_role", {})[role] = sha256_digest(
            binding.encode("utf-8")
        )
        if degree > 1:
            layout.setdefault("rank_artifact_digests_by_role", {})[role] = [
                sha256_digest((binding + "#" + str(rank)).encode("utf-8"))
                for rank in range(degree)
            ]
        for field, source in (
            ("resources_by_role", base_resources),
            ("weight_bytes_by_role", base_weights),
        ):
            layout.setdefault(field, {})[role] = copy.deepcopy(source[base_role])
        for layer in range(begin, finish):
            for kind in ("key", "value"):
                in_name = f"past_{kind}.{layer}"
                out_name = f"present_{kind}.{layer}"
                layout.setdefault("state_inputs", {}).setdefault(role, {})[in_name] = list(
                    base_inputs[in_name]
                )
                layout.setdefault("state_outputs", {}).setdefault(role, {})[out_name] = list(
                    base_outputs[out_name]
                )
        begin = finish
    if len(roles) > 1 and all(degree == 1 for degree in tensor_degrees):
        layout["resources_from_whole_model"] = True
    layout["input_ingress_role"] = roles[0]
    layout["result_egress_role"] = roles[-1]
    layout["roles"] = roles
    layout["layer_ranges"] = ranges

    catalog["model"]["graph_digest"] = planning_graph_digest(
        model["model_name"], model["source_revision"], model["precision"], ranges
    )
    catalog["state_inputs"] = layout.pop("state_inputs")
    catalog["state_outputs"] = layout.pop("state_outputs")
    layout["kind"] = "QWEN"
    layout["model_family"] = "qwen"
    catalog["splitter"] = layout
    return catalog


def derive_layout_catalog_with_prefix(
    full_catalog: dict,
    layer_counts: list,
    tensor_degrees: list,
    *,
    prefix: Path | None,
    use_native: bool,
) -> tuple[dict, str]:
    """Derive a fixed layout, preferring the installed native binary.

    Returns ``(catalog, source)`` where source is ``"native-derive-qwen-layouts"``
    or ``"python-mirror"``.  The installed binary is authoritative; the python
    mirror produces the same single-layout document for dry-run/offline use.
    """
    binary = (Path(prefix) / "bin" / "DI_NativeRequester") if prefix else None
    if use_native and binary is not None and binary.is_file():
        import tempfile

        with tempfile.TemporaryDirectory(prefix="spec295-derive-") as tmp:
            domain = Path(tmp) / "domain.json"
            domain.write_text(
                json.dumps(
                    {
                        "catalog": full_catalog,
                        "layouts": [
                            {
                                "layer_counts": list(layer_counts),
                                "tensor_degrees": list(tensor_degrees),
                            }
                        ],
                        "max_candidates": 1,
                    }
                ),
                encoding="utf-8",
            )
            completed = subprocess.run(
                [str(binary), "--derive-qwen-layouts", str(domain)],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=120,
                check=False,
            )
            if completed.returncode != 0:
                raise SuiteError(
                    "DI_NativeRequester --derive-qwen-layouts failed: "
                    + completed.stderr.strip()[:400]
                )
            return json.loads(completed.stdout), "native-derive-qwen-layouts"
    return derive_layout_catalog(full_catalog, layer_counts, tensor_degrees), "python-mirror"


def synthetic_tokens(run_id: str, turn: int, count: int) -> list:
    """Deterministic token IDs for the frozen two-turn fixture.

    Token IDs are valid Qwen3 vocabulary indices; the model-reference oracle
    checks generated output against a reference computed from the same input
    IDs, so no tokenizer invocation is needed at profile-build time.
    """
    seed = int(hashlib.sha256(f"{run_id}|turn{turn}".encode()).hexdigest()[:16], 16)
    import random

    rng = random.Random(seed)
    return [rng.randrange(1, 151936) for _ in range(count)]


def generation_id(run_id: str, turn: int) -> str:
    return hashlib.sha256(f"{run_id}|generation|{turn}".encode()).hexdigest()[:32]


# ---------------------------------------------------------------------------
# Plan / run expansion
# ---------------------------------------------------------------------------


def load_manifest(path: Path) -> dict:
    manifest = load_json(path)
    if manifest.get("schema") != "ndnsf-spec295-tier-b-manifest-v1":
        raise SuiteError(f"unexpected manifest schema in {path}")
    if manifest.get("study") == "paired-capacity":
        ids = [s["scenario_id"] for s in manifest["scenarios"]]
        if not ids or len(set(ids)) != len(ids) or any(
            not re.fullmatch(r"[A-Za-z0-9-]+", name) for name in ids
        ) or any(s["suite"] not in {f"S{i}" for i in range(1, 9)}
                 for s in manifest["scenarios"]):
            raise SuiteError("invalid capacity study scenario identifiers")
        if len(expand_runs(manifest)) != manifest["planned_boots"]:
            raise SuiteError("capacity study boot count mismatch")
        return manifest
    if len(manifest.get("scenarios", [])) != 132:
        raise SuiteError(f"manifest must contain 132 scenarios, got {len(manifest.get('scenarios', []))}")
    if len(manifest.get("s9_runs", [])) != 50:
        raise SuiteError(f"manifest must contain 50 s9_runs, got {len(manifest.get('s9_runs', []))}")
    if manifest.get("planned_boots") != 600:
        raise SuiteError(f"manifest planned_boots must be 600, got {manifest.get('planned_boots')}")
    return manifest


def _layout_requirement(layout: str) -> int:
    try:
        return int(LAYOUTS[layout]["roles"])
    except KeyError as error:
        raise SuiteError(f"unknown layout {layout!r}") from error


def expand_runs(manifest: dict, *, suites: list | None = None, scenario_id: str | None = None) -> list:
    """Expand the manifest into ordered run descriptors.

    One run per scenario x strategy x repeat for S1..S8, plus the 50 S9
    ablation runs.  ``suites`` filters by suite name (e.g. ``["S1"]``);
    ``scenario_id`` restricts to one S1..S8 scenario (S9 runs are excluded when
    a scenario filter is set).  Each run is feasibility-checked against its
    scenario's Provider count; infeasible runs are kept (so the plan and boot
    accounting stay complete) with ``feasible: False`` and a reason.
    """
    suite_filter = set(suites) if suites else None
    scenarios = manifest["scenarios"]
    by_id = {scenario["scenario_id"]: scenario for scenario in scenarios}
    runs = []

    for scenario in scenarios:
        sid = scenario["scenario_id"]
        suite = scenario["suite"]
        if suite_filter is not None and suite not in suite_filter:
            continue
        if scenario_id is not None and sid != scenario_id:
            continue
        n_providers = int(scenario["topology"]["providers"])
        if manifest.get("study") == "paired-capacity" and not 2 <= n_providers <= 16:
            raise SuiteError("V4 dynamic placement requires a roster of 2..16 providers")
        for strategy in scenario["strategies"]:
            layout = STRATEGY_LAYOUT[strategy]
            adaptive = layout == "adaptive-joint"
            score_mode = "request-cost" if strategy == "v4-legacy" else "request-cost-v2"
            if scenario.get("calibration_probe"):
                if strategy not in ("single", "tp-2-sym", "tp-4-sym"):
                    raise SuiteError("calibration needs a fixed single or symmetric TP layout")
                score_mode = "network-only"
            required = _layout_requirement(layout)
            for repeat in range(1, int(scenario["repeats"]) + 1):
                run_id = f"{sid}-{strategy}-r{repeat}"
                feasible = n_providers >= required
                runs.append(
                    {
                        "run_id": run_id,
                        "suite": suite,
                        "scenario_id": sid,
                        "strategy": strategy,
                        "layout": layout,
                        "adaptive": adaptive,
                        "score_mode": score_mode,
                        "repeat": repeat,
                        "providers": n_providers,
                        "required_providers": required,
                        "feasible": feasible,
                        "infeasible_reason": (
                            None
                            if feasible
                            else f"PROVIDER_COUNT_BELOW_LAYOUT_ROLES: "
                            f"layout {layout} requires {required}, scenario has {n_providers}"
                        ),
                        "expected_turns": int(scenario["placement"]["expected_turns"]),
                        "workload": copy.deepcopy(scenario["workload"]),
                        "link": copy.deepcopy(scenario["topology"]["link"]),
                        "overrides": None,
                        "s9_ablation": None,
                        "calibration": "v2",
                        "max_assembled_override": None,
                        "tensor_rank_weights": (
                            [1, 2] if layout == "tp-2-asym" else None
                        ),
                        "base_scenario": scenario,
                    }
                )

    for s9 in manifest.get("s9_runs", []):
        suite = s9["suite"]
        if suite_filter is not None and suite not in suite_filter:
            continue
        if scenario_id is not None and s9["base_scenario_id"] != scenario_id:
            continue
        base = by_id[s9["base_scenario_id"]]
        ablation = s9["ablation"]
        layout = s9["layout"]
        strategy = s9["strategy"]
        n_providers = int(base["topology"]["providers"])
        adaptive = layout == "adaptive-joint"
        score_mode = "request-cost" if ablation == S9_ABLATION_NETWORK else "request-cost-v2"
        expected_turns = (
            1 if ablation == S9_ABLATION_WARM else int(base["placement"]["expected_turns"])
        )
        max_assembled = (
            1140850688 if ablation == S9_ABLATION_COLD else None
        )
        calibration = "v1" if ablation == S9_ABLATION_CALIBRATION_V1 else "v2"
        required = _layout_requirement(layout)
        feasible = n_providers >= required
        runs.append(
            {
                "run_id": s9["run_id"],
                "suite": "S9",
                "scenario_id": s9["base_scenario_id"],
                "strategy": strategy,
                "layout": layout,
                "adaptive": adaptive,
                "score_mode": score_mode,
                "repeat": 1,
                "providers": n_providers,
                "required_providers": required,
                "feasible": feasible,
                "infeasible_reason": (
                    None
                    if feasible
                    else f"PROVIDER_COUNT_BELOW_LAYOUT_ROLES: layout {layout} requires "
                    f"{required}, base scenario has {n_providers}"
                ),
                "expected_turns": expected_turns,
                "workload": copy.deepcopy(base["workload"]),
                "link": copy.deepcopy(base["topology"]["link"]),
                "overrides": copy.deepcopy(s9["overrides"]),
                "s9_ablation": ablation,
                "calibration": calibration,
                "max_assembled_override": max_assembled,
                "tensor_rank_weights": [1, 2] if layout == "tp-2-asym" else None,
                "base_scenario": base,
            }
        )
    return runs


def build_plan(
    manifest: dict,
    *,
    suites: list | None = None,
    scenario_id: str | None = None,
    manifest_path: Path | None = None,
) -> dict:
    """Return the dry-run plan document (pure function of the manifest)."""
    runs = expand_runs(manifest, suites=suites, scenario_id=scenario_id)
    plan_runs = []
    by_suite: dict[str, int] = {}
    for run in runs:
        by_suite[run["suite"]] = by_suite.get(run["suite"], 0) + 1
        plan_runs.append(
            {
                "run_id": run["run_id"],
                "suite": run["suite"],
                "scenario_id": run["scenario_id"],
                "strategy": run["strategy"],
                "layout": run["layout"],
                "adaptive": run["adaptive"],
                "score_mode": run["score_mode"],
                "repeat": run["repeat"],
                "providers": run["providers"],
                "feasible": run["feasible"],
                "infeasible_reason": run["infeasible_reason"],
                "calibration": run["calibration"],
                "expected_turns": run["expected_turns"],
                "overrides": run["overrides"],
                "profile_id": f"spec295-{run['run_id']}",
            }
        )
    return {
        "schema": SCHEMA_PLAN,
        "dry_run": True,
        "manifest": str(manifest_path) if manifest_path else None,
        "manifest_seed": manifest.get("seed"),
        "manifest_planned_boots": manifest.get("planned_boots"),
        "total_runs": len(runs),
        "feasible_runs": sum(1 for run in runs if run["feasible"]),
        "infeasible_runs": [
            {"run_id": run["run_id"], "reason": run["infeasible_reason"]}
            for run in runs
            if not run["feasible"]
        ],
        "runs_by_suite": by_suite,
        "runs": plan_runs,
    }


# ---------------------------------------------------------------------------
# Per-run profile construction
# ---------------------------------------------------------------------------


def _topology_and_egress(providers: list, link: dict) -> tuple[str, list]:
    """Star topology + bidirectional egress rows for one scenario."""
    leaves = ["requester"] + [f"provider{index}" for index in range(len(providers))]
    delay_us = int(link["delay_us"])
    delay_ms = delay_us / 1000.0
    delay_text = f"{delay_ms:g}ms"
    bandwidth = int(link["bandwidth_mbps"])
    loss = link["loss_percent"]
    loss_text = str(int(loss)) if float(loss).is_integer() else repr(float(loss))
    jitter_us = int(link["jitter_us"])

    unshaped = bandwidth > 1000 and float(loss) == 0 and jitter_us == 0
    nodes = ["requester", "router"] + [f"provider{index}" for index in range(len(providers))]
    lines = ["[nodes]"] + [f"{name}: _" for name in nodes]
    lines.append("")
    lines.append("[links]")
    for leaf in leaves:
        if unshaped:
            lines.append(f"{leaf}:router delay={delay_text}")
        else:
            lines.append(f"{leaf}:router delay={delay_text} bw={bandwidth} loss={loss_text}")
    topology = "\n".join(lines) + "\n"

    egress = []
    if not unshaped:
        for leaf in leaves:
            for source, target in ((leaf, "router"), ("router", leaf)):
                egress.append(
                    {
                        "from": source,
                        "to": target,
                        "mbps": bandwidth,
                        "delay_us": delay_us,
                        "queue_packets": 4096,
                        "jitter_us": jitter_us,
                        "loss_percent": loss,
                    }
                )
    return topology, egress


def _provider_resources(provider: dict, index: int, link: dict) -> dict:
    """Map scenario provider facts onto deployment resource limits.

    cpu_threads -> cpus + onnx-cpu-threads; cpu_millicores -> limit-cpu-millicores;
    host_memory_gib -> limit-memory-mib; staging_gib -> limit-disk-mib;
    disk_media -> disk-media; worker_count -> workers.  cpu_throttled_ratio,
    queue_depth, estimated_wait_ms and residency are provider runtime/probe facts
    and are not configurable through the local profile; the runner records them
    as observed-at-runtime expectations.
    """
    cpu_threads = max(1, int(provider["cpu_threads"]))
    millicores = max(1, int(provider["cpu_millicores"]))
    # The deployment config owner requires:
    #   limit-cpu-millicores <= actor.resources.cpus * 1000
    #   onnx-cpu-threads <= min(4096, budget // 1000)   (when declared)
    # Actor cpus is therefore max(cpu_threads, ceil(millicores/1000)); onnx
    # threads follow the effective budget and are omitted when the budget is
    # below one full core (the native default of 1 cannot be declared then).
    cpus = max(cpu_threads, (millicores + 999) // 1000)
    # The deployment owner bounds onnx threads by floor(budget / 1000), not by
    # the core count; a fractional-core provider cannot declare onnx threads
    # (native default 1) and keeps its bucket from the provider's cpus.
    onnx_threads = min(cpu_threads, millicores // 1000)
    onnx_threads = max(0, onnx_threads)
    host_mib = max(128, int(round(float(provider["host_memory_gib"]) * 1024)))
    disk_mib = max(128, int(round(float(provider["staging_gib"]) * 1024)))
    nic_mbps = max(1, int(link["bandwidth_mbps"]))
    resources = {
        "cpus": cpus,
        "limit-cpu-millicores": millicores,
        "limit-memory-mib": host_mib,
        "limit-disk-mib": disk_mib,
        "limit-nic-mbps": nic_mbps,
        # Tier B provider rows do not carry disk_media (only Tier A does);
        # the maintained MiniNDN CPU host uses nvme for local assembly.
        "disk-media": provider.get("disk_media", "nvme"),
        "exact-packet-disk-mib": min(1024, disk_mib),
        "nic-interface": f"provider{index}-eth0",
        "workers": max(1, int(provider["worker_count"])),
    }
    if onnx_threads >= 1:
        resources["onnx-cpu-threads"] = onnx_threads
    return resources


def deployment_provider_resources(deployment: dict) -> dict:
    """Extract only effective limits from the deployment checked by the launcher."""
    budgets = {}
    for actor in deployment["actors"]:
        if actor["kind"] == "provider":
            limits = {k: v for k, v in actor["parameters"].items()
                      if k.startswith("limit-") or k in (
                          "onnx-cpu-threads", "workers", "disk-media", "nic-interface",
                          "exact-packet-disk-mib")}
            budgets[actor["id"]] = dict(limits, cpus=actor["resources"]["cpus"])
    return budgets


def _calibration_bytes(run: dict, *, dry_run: bool, calibration_v2: Path, calibration_v1: Path) -> tuple[bytes, str]:
    """Select calibration artifact bytes for one run and report provenance.

    Real runs require the measured v2 artifact (or the v1 fixture for the
    ``ablate-cpu-v2`` ablation); a PLACEHOLDER v2 status file is refused in real
    mode.  Dry-run falls back to the v1 fixture bytes as a structural stand-in
    when calibration-v2.json is absent and says so.
    """
    if run["score_mode"] == "network-only":
        return b"", ""
    if run["calibration"] == "v1":
        if not calibration_v1.is_file():
            raise SuiteError(f"calibration-v1 fixture missing: {calibration_v1}")
        return calibration_v1.read_bytes(), "calibration-v1.json"
    v2 = Path(calibration_v2)
    v1 = Path(calibration_v1)
    status = v2.with_name(v2.name + ".status.json")
    if v2.is_file():
        if not dry_run and status.is_file():
            try:
                status_doc = load_json(status)
            except (OSError, json.JSONDecodeError):
                status_doc = {}
            if status_doc.get("status") == "PLACEHOLDER":
                raise SuiteError(
                    f"refusing real run: {v2} is a PLACEHOLDER artifact "
                    f"({status}); run Experiments/calibrate_qwen06b_cpu.py on a "
                    "prefix+root+MiniNDN host to produce measured calibration-v2.json"
                )
        return v2.read_bytes(), "calibration-v2.json"
    if not dry_run:
        raise SuiteError(
            f"calibration-v2.json missing at {v2}: run "
            "Experiments/calibrate_qwen06b_cpu.py on a prefix+root+MiniNDN host "
            "before real Tier B runs (the manifest records status "
            "'pending-calibration-v2-run')"
        )
    if not v1.is_file():
        raise SuiteError(f"neither calibration-v2.json nor calibration-v1.json present in {v2.parent}")
    return v1.read_bytes(), "calibration-v1.json (dry-run structural stand-in; calibration-v2 pending)"


def build_profile(
    scenario: dict,
    strategy: str,
    run_id: str,
    *,
    base_profile: dict,
    full_catalog: dict,
    generation_options: dict,
    recipe: dict,
    calibration_bytes: bytes,
    calibration_note: str = "calibration-v2.json",
    layout: str | None = None,
    adaptive: bool | None = None,
    score_mode: str | None = None,
    expected_turns: int | None = None,
    max_assembled_override: int | None = None,
    tensor_rank_weights: list | None = None,
    prefix: Path | None = None,
    use_native: bool = False,
    base_pp_budgets: dict | None = None,
    context_capacity: int | None = None,
) -> tuple[dict, dict, list]:
    """Build one per-run local profile and its artifacts in memory.

    Returns ``(profile, artifacts, notes)``.  ``artifacts`` maps the artifact
    file name to bytes; the profile references them by relative path with
    bytes+sha256, matching ``Experiments/prepare-native-deployment.py``'s
    ``ndnsf-experiment-local-profile-v1`` contract.  ``notes`` records scenario
    facts that the runner cannot configure (observed at runtime) and the
    actual two-turn execution vs expected_turns horizon.

    Raises :class:`ProfileError` when the scenario cannot host the layout
    (fewer Providers than roles) or when a structural check fails.
    """
    layout = layout or STRATEGY_LAYOUT[strategy]
    if layout not in LAYOUTS:
        raise ProfileError(f"unknown layout {layout!r}")
    adaptive = (layout == "adaptive-joint") if adaptive is None else adaptive
    if score_mode is None:
        score_mode = "request-cost" if strategy == "v4-legacy" else "request-cost-v2"
    provider_rows = scenario["providers"]
    n_providers = len(provider_rows)
    required = _layout_requirement(layout)
    if n_providers < required:
        raise ProfileError(
            f"layout {layout} requires {required} Providers, scenario "
            f"{scenario.get('scenario_id')} has {n_providers}"
        )
    link = scenario["topology"]["link"]
    workload = scenario["workload"]
    placement = scenario["placement"]
    if expected_turns is None:
        expected_turns = int(placement["expected_turns"])
    notes = [
        "runtime executes two independent TOKEN_FINAL (outputMode=FULL) frozen turns "
        f"(invocationV3 contract); expectedTurns={expected_turns} encodes the "
        "amortization horizon from the scenario",
        "scenario provider cpu_throttled_ratio / queue_depth / estimated_wait_ms / "
        "residency are provider probe facts observed at runtime and are not "
        "configurable through the local profile",
    ]

    catalog = copy.deepcopy(full_catalog)
    layers = catalog["splitter"]["layer_ranges"][-1][1]
    material_profile = scenario.get("layer_resource_profile")
    if material_profile and material_profile["layers"] != layers:
        raise ProfileError("layer profile and source catalog disagree")
    if adaptive:
        splitter = catalog["splitter"]
        splitter["adaptive"] = True
        splitter["layer_resource_profile"] = copy.deepcopy(material_profile or QWEN06B_LAYER_RESOURCE_PROFILE)
        contract = recipe.get("modelContract", {})
        if "linear_attention" in contract.get("layer_types", []):
            from qwen_catalog_layout import hybrid_state_bytes_by_layer

            needed = workload["input_tokens"] + workload["generated_tokens"]
            capacity = needed if context_capacity is None else context_capacity
            if (type(capacity) is not int or not needed <= capacity <= contract["max_position_embeddings"]
                    or len(contract["layer_types"]) != layers):
                raise ProfileError("invalid mixed-attention context or layer count")
            # The adaptive splitter prorates the whole-model budget by layer count.
            # Cover even a short stage consisting only of the largest state type.
            state = hybrid_state_bytes_by_layer(contract, capacity)
            role, = splitter["roles"]
            resource = splitter["resources_by_role"][role]
            resource["kv_bytes"] = max(resource["kv_bytes"], layers * max(state))
            notes.append(f"mixed-attention context={capacity} state_bytes={sum(state)} "
                         f"adaptive_budget={resource['kv_bytes']}")
        max_assembled = (catalog["recipe"]["max_assembled_bytes"] if material_profile
                         else FULL_MAX_ASSEMBLED_BYTES)
        if max_assembled_override is not None:
            max_assembled = int(max_assembled_override)
        catalog["recipe"]["max_assembled_bytes"] = max_assembled
        catalog_source = "adaptive-whole-model"
    else:
        layout_spec = LAYOUTS[layout]
        counts = layout_spec["layer_counts"]
        if material_profile:
            n = len(counts)
            counts = [(i + 1) * layers // n - i * layers // n for i in range(n)]
        if layout == "pp-offset":
            cut = scenario.get("control_cut", layers * 3 // 8)
            if type(cut) is not int or not 0 < cut < layers or cut * 2 == layers:
                raise ProfileError("expected a noncentral PP cut inside the model")
            counts = [cut, layers - cut]
        catalog, catalog_source = derive_layout_catalog_with_prefix(
            full_catalog,
            counts,
            layout_spec["tensor_degrees"],
            prefix=prefix,
            use_native=use_native,
        )
        max_assembled = (
            full_catalog["recipe"]["max_assembled_bytes"] if material_profile or
            scenario.get("assembly_probe") else
            FULL_MAX_ASSEMBLED_BYTES
            if layout == "single"
            else 2 * int(catalog["recipe"]["max_source_bytes"])
            if any(degree > 1 for degree in layout_spec["tensor_degrees"])
            else LEGACY_PP_MAX_ASSEMBLED_BYTES
        )
        if max_assembled_override is not None:
            max_assembled = int(max_assembled_override)
        catalog["recipe"]["max_assembled_bytes"] = max_assembled
        if adaptive:
            raise ProfileError("non-adaptive layout cannot be marked adaptive")
    notes = [note for note in notes if note]
    notes.append(
        f"layout={layout} catalog={catalog_source} score_mode={score_mode} "
        f"adaptive={adaptive} max_assembled_bytes={catalog['recipe']['max_assembled_bytes']}"
    )
    if tensor_rank_weights is not None:
        notes.append(f"tensorRankWeights={tensor_rank_weights} (asymmetric TP 1:2)")

    topology_text, egress = _topology_and_egress(provider_rows, link)
    providers = []
    for index, provider in enumerate(provider_rows):
        providers.append(
            {
                "node": f"provider{index}",
                "gpu_devices": [],
                "resources": _provider_resources(provider, index, link),
            }
        )
        if material_profile:
            providers[-1]["resources"]["admission-lease-ttl-ms"] = base_profile["budgets"]["requestTimeoutMs"]
    # The requester node hosts controller+authority+requester+repo (one CPU
    # each) plus the NFD forwarder; provider nodes host one Provider plus NFD.
    nodes = [
        {"id": "requester", "host": "requester", "cpus": 8, "gpu_devices": []},
        {"id": "router", "host": "router", "cpus": 4, "gpu_devices": []},
    ]
    for index, provider in enumerate(provider_rows):
        provider_cpus = providers[index]["resources"]["cpus"]
        nodes.append(
            {
                "id": f"provider{index}",
                "host": f"provider{index}",
                "cpus": provider_cpus + 2,
                "gpu_devices": [],
            }
        )

    # Keep workloads paired even though deployments and generation IDs differ.
    input_key = scenario.get("input_group", scenario["scenario_id"]) + "-" + run_id.rsplit("-", 1)[-1]
    turns = []
    for turn_index in range(2):
        turns.append(
            {
                "input_tokens": synthetic_tokens(input_key, turn_index, int(workload["input_tokens"])),
                "generation": {
                    "generationId": generation_id(run_id, turn_index),
                    "maxNewTokens": int(workload["generated_tokens"]),
                },
            }
        )

    gen_options = copy.deepcopy(generation_options)
    gen_options["outputMode"] = "FULL"
    artifacts = {
        "recipe.json": canonical_json(recipe).encode("utf-8"),
        "catalog.json": canonical_json(catalog).encode("utf-8"),
        "generation.json": canonical_json(gen_options).encode("utf-8"),
        "topology.conf": topology_text.encode("utf-8"),
        "calibration.json": bytes(calibration_bytes),
    }
    budgets = copy.deepcopy(base_profile["budgets"])
    if not material_profile:
        budgets["maxPreparedBytes"] = 6417469728
        budgets["storageBytes"] = 8589934592
    if not material_profile and base_pp_budgets and isinstance(base_pp_budgets.get("storageBytes"), int):
        budgets["storageBytes"] = base_pp_budgets["storageBytes"]
    budgets["queueWaitBoundMsPerItem"] = int(placement["queue_wait_bound_ms_per_item"])

    profile = {
        "schema": "ndnsf-experiment-local-profile-v1",
        "id": f"spec295-{run_id}",
        "assetRecipe": artifact("recipe.json", artifacts["recipe.json"]),
        "catalog": artifact("catalog.json", artifacts["catalog.json"]),
        "generationOptions": artifact("generation.json", artifacts["generation.json"]),
        "model": copy.deepcopy(base_profile["model"]),
        "canonicalGraphIdentity": base_profile["canonicalGraphIdentity"],
        "requestIdentities": copy.deepcopy(base_profile["requestIdentities"]),
        "budgets": budgets,
        "placementMode": "dynamic",
        "requireResourceEvidence": True,
        "placementScoreMode": score_mode,
        "expectedTurns": int(expected_turns),
        "maxPolicyMs": 15000 if (not adaptive and score_mode != "request-cost-v2" and layout in ("tp-2-sym", "tp-4-sym")) else 2000,
        "maxCandidates": 8,
        "placementCalibration": artifact("calibration.json", artifacts["calibration.json"]),
        "fixture": {"turns": turns},
        "platform": {
            "kind": "minindn",
            "topology": artifact("topology.conf", artifacts["topology.conf"]),
            "default_node": "requester",
            "actor_nodes": {
                "controller": "requester",
                "authority": "requester",
                "requester": "requester",
                "repo": "requester",
            },
        },
        "providers": providers,
        "nodes": nodes,
    }
    if egress:
        profile["platform"]["egress"] = egress
    if "forwarder" in scenario["topology"]:
        profile["platform"]["forwarder"] = scenario["topology"]["forwarder"]
    if "mtu" in scenario["topology"]:
        profile["platform"]["mtu"] = int(scenario["topology"]["mtu"])
    if score_mode == "network-only":
        del profile["placementCalibration"]
        del artifacts["calibration.json"]
    if adaptive:
        profile["adaptive"] = True
    if tensor_rank_weights is not None:
        profile["tensorRankWeights"] = list(tensor_rank_weights)
    if calibration_note:
        profile["calibrationSource"] = calibration_note
    validate_profile_structure(profile, artifacts)
    return profile, artifacts, notes


def validate_profile_structure(profile: dict, artifacts: dict) -> None:
    """Self-contained structural validation mirroring the prepare-script checks.

    Only validates the fields the runner constructs; the native preparation
    script remains the authority for the full contract.  Raises
    :class:`ProfileError` with the first violation.
    """
    errors = []
    if profile.get("schema") != "ndnsf-experiment-local-profile-v1":
        errors.append("schema")
    if re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]*", str(profile.get("id", ""))) is None:
        errors.append("id")
    for field in ("assetRecipe", "catalog", "generationOptions"):
        row = profile.get(field, {})
        name = row.get("path") if isinstance(row, dict) else None
        if name not in artifacts or artifact(name, artifacts[name]) != row:
            errors.append(field)
    budgets = profile.get("budgets", {})
    for field in (
        "maxPreparedBytes",
        "conversationRetentionMs",
        "requestTimeoutMs",
        "permissionWaitMs",
        "noProgressMs",
        "publicationMarginBytes",
        "storageBytes",
        "bootstrapMs",
        "largeDataImsLimit",
    ):
        if type(budgets.get(field)) is not int or budgets[field] <= 0:
            errors.append("budgets." + field)
    if "queueWaitBoundMsPerItem" in budgets and (
        type(budgets["queueWaitBoundMsPerItem"]) is not int
        or budgets["queueWaitBoundMsPerItem"] < 0
    ):
        errors.append("budgets.queueWaitBoundMsPerItem")
    if re.fullmatch(r"sha256:[0-9a-f]{64}", str(profile.get("canonicalGraphIdentity", ""))) is None:
        errors.append("canonicalGraphIdentity")
    identities = profile.get("requestIdentities", {})
    for field in ("taskDescriptor", "adapterComposition", "inputLayout"):
        if re.fullmatch(r"sha256:[0-9a-f]{64}", str(identities.get(field, ""))) is None:
            errors.append("requestIdentities." + field)
    platform = profile.get("platform", {})
    if platform.get("kind") != "minindn":
        errors.append("platform.kind")
    topology_row = platform.get("topology", {})
    topology_name = topology_row.get("path") if isinstance(topology_row, dict) else None
    if topology_name not in artifacts or artifact(topology_name, artifacts[topology_name]) != topology_row:
        errors.append("platform.topology")
    if "forwarder" in platform and platform["forwarder"] != "fast":
        errors.append("platform.forwarder")
    if "mtu" in platform and (type(platform["mtu"]) is not int or not 68 <= platform["mtu"] <= 65535):
        errors.append("platform.mtu")
    if "egress" in platform:
        egress = platform["egress"]
        if not isinstance(egress, list) or not egress:
            errors.append("platform.egress")
        else:
            seen = set()
            for row in egress:
                pair = (row.get("from"), row.get("to"))
                if pair in seen or pair[0] == pair[1]:
                    errors.append("platform.egress.duplicate")
                seen.add(pair)
                for key in ("mbps", "delay_us", "queue_packets"):
                    if type(row.get(key)) is not int or row[key] < 1:
                        errors.append("platform.egress." + key)
                if row.get("queue_packets", 0) > 4096 or row.get("mbps", 0) > 1000:
                    errors.append("platform.egress.bound")
                if row.get("delay_us", 0) > 100000:
                    errors.append("platform.egress.delay_us")
                if type(row.get("jitter_us")) is not int or row["jitter_us"] > 100000:
                    errors.append("platform.egress.jitter_us")
                loss = row.get("loss_percent")
                if isinstance(loss, bool) or not isinstance(loss, (int, float)) or not 0 <= loss <= 100:
                    errors.append("platform.egress.loss_percent")
    nodes = profile.get("nodes", [])
    node_ids = [row.get("id") for row in nodes]
    if len(set(node_ids)) != len(node_ids):
        errors.append("nodes.duplicate")
    for row in nodes:
        if type(row.get("cpus")) is not int or row["cpus"] <= 0:
            errors.append("nodes.cpus")
    providers = profile.get("providers", [])
    if not providers:
        errors.append("providers")
    for index, row in enumerate(providers):
        if row.get("node") != f"provider{index}":
            errors.append(f"providers[{index}].node")
        resources = row.get("resources", {})
        allowed = {
            "cpus",
            "limit-memory-mib",
            "limit-disk-mib",
            "limit-nic-mbps",
            "disk-media",
            "limit-cpu-millicores",
            "nic-interface",
            "admission-lease-ttl-ms",
            "onnx-cpu-threads",
            "exact-packet-disk-mib",
            "workers",
        }
        if set(resources) - allowed or not {"cpus", "limit-memory-mib", "limit-disk-mib",
                                            "limit-nic-mbps", "disk-media"} <= set(resources):
            errors.append(f"providers[{index}].resources")
        cpus = resources.get("cpus", 0)
        if resources.get("limit-cpu-millicores", cpus * 1000) > cpus * 1000:
            errors.append(f"providers[{index}].limit-cpu-millicores")
        if "onnx-cpu-threads" in resources and (
            resources["onnx-cpu-threads"] > min(
                4096, resources.get("limit-cpu-millicores", cpus * 1000) // 1000
            )
            or resources["onnx-cpu-threads"] < 1
        ):
            errors.append(f"providers[{index}].onnx-cpu-threads")
        if re.fullmatch(r"[A-Za-z0-9_.-]{1,15}", str(resources.get("nic-interface", ""))) is None:
            errors.append(f"providers[{index}].nic-interface")
    if "provider0" not in node_ids or "requester" not in node_ids or "router" not in node_ids:
        errors.append("nodes.required")
    if platform.get("default_node") not in node_ids:
        errors.append("platform.default_node")
    for actor, node in platform.get("actor_nodes", {}).items():
        if actor not in ("controller", "authority", "requester", "repo") or node not in node_ids:
            errors.append("platform.actor_nodes")
    if "adaptive" in profile and type(profile["adaptive"]) is not bool:
        errors.append("adaptive")
    mode = profile.get("placementMode", "fixed")
    if mode not in ("dynamic", "fixed"):
        errors.append("placementMode")
    if "expectedTurns" in profile and (
        type(profile["expectedTurns"]) is not int or profile["expectedTurns"] <= 0
    ):
        errors.append("expectedTurns")
    if "maxPolicyMs" in profile and (
        type(profile["maxPolicyMs"]) is not int
        or not 0 < profile["maxPolicyMs"] <= (2000 if profile.get("adaptive") else 60000)
    ):
        errors.append("maxPolicyMs")
    if "maxCandidates" in profile and (
        type(profile["maxCandidates"]) is not int or not 2 <= profile["maxCandidates"] <= 16
    ):
        errors.append("maxCandidates")
    if profile.get("requireResourceEvidence") is not True:
        errors.append("requireResourceEvidence")
    if mode == "dynamic" and profile.get("placementScoreMode") not in ALLOWED_SCORE_MODES:
        errors.append("placementScoreMode")
    calibration_row = profile.get("placementCalibration")
    if mode == "dynamic" and profile.get("placementScoreMode") != "network-only" and (
        not isinstance(calibration_row, dict) or calibration_row.get("path") not in artifacts
    ):
        errors.append("placementCalibration")
    catalog = json.loads(artifacts["catalog.json"].decode("utf-8"))
    split = catalog.get("splitter", {})
    adaptive_catalog = split.get("adaptive") is True
    if adaptive_catalog:
        if profile.get("adaptive") is not True:
            errors.append("adaptive-profile-flag")
        profile_keys = set(split.get("layer_resource_profile", {}))
        required = {
            "layers",
            "hidden",
            "vocab",
            "weight_bytes",
            "embedding_bytes",
            "activation_bytes",
            "workspace_bytes",
            "transient_bytes",
        }
        if not required <= profile_keys or profile_keys - {
            "layers",
            "hidden",
            "vocab",
            "weight_bytes",
            "embedding_bytes",
            "kv_bytes_per_token",
            "kv_bytes_at_ref_context",
            "ref_context_tokens",
            "activation_bytes",
            "workspace_bytes",
            "transient_bytes",
        }:
            errors.append("layer_resource_profile")
    elif profile.get("adaptive") is True:
        errors.append("adaptive-without-adaptive-catalog")
    model = profile.get("model", {})
    if (
        model.get("repository") != catalog.get("model", {}).get("model_name")
        or model.get("revision") != catalog.get("model", {}).get("source_revision")
        or model.get("precision") != catalog.get("model", {}).get("precision")
        or model.get("quantization") != catalog.get("model", {}).get("quantization_subtype")
    ):
        errors.append("model-contract")
    fixture = profile.get("fixture", {})
    turns = fixture.get("turns", [])
    if not isinstance(turns, list) or len(turns) != 2:
        errors.append("fixture.turns")
    else:
        generation_ids = []
        for index, turn in enumerate(turns):
            tokens = turn.get("input_tokens", [])
            if not tokens or any(type(token) is not int or not 0 <= token < 2**63 for token in tokens):
                errors.append(f"fixture.turns[{index}].input_tokens")
            generation = dict(json.loads(artifacts["generation.json"].decode("utf-8")))
            generation.update(turn.get("generation", {}))
            if generation.get("useCache") is not True:
                errors.append(f"fixture.turns[{index}].useCache")
            if generation.get("outputMode") not in ("FULL", "TOKEN_STREAMING"):
                errors.append(f"fixture.turns[{index}].outputMode")
            if type(generation.get("maxNewTokens")) is not int or generation["maxNewTokens"] <= 0:
                errors.append(f"fixture.turns[{index}].maxNewTokens")
            gid = generation.get("generationId")
            if gid is not None:
                if (re.fullmatch(r"[0-9a-f]{32}", str(gid)) is None or
                        (generation.get("outputMode") == "FULL" and gid == "0" * 32)):
                    errors.append(f"fixture.turns[{index}].generationId")
                generation_ids.append(gid)
        if generation_ids and len(set(generation_ids)) != len(generation_ids):
            errors.append("fixture.turns.generationIds")
    if errors:
        raise ProfileError("invalid local profile: " + ", ".join(errors))


def write_profile(profile_dir: Path, profile: dict, artifacts: dict) -> Path:
    """Write profile.json and its artifacts into ``profile_dir``."""
    profile_dir = Path(profile_dir)
    profile_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    for name, data in artifacts.items():
        path = profile_dir / name
        path.write_bytes(data)
        os.chmod(path, 0o600)
    target = profile_dir / "profile.json"
    target.write_text(json.dumps(profile, indent=2) + "\n", encoding="utf-8")
    os.chmod(target, 0o600)
    return target


def prepare_run_inputs(run: dict, args, *, base_profile: dict, full_catalog: dict,
                       generation_options: dict, recipe: dict,
                       base_pp_budgets: dict | None) -> tuple[Path, dict, dict, list]:
    """Build + write one run's profile; returns (profile_dir, profile, artifacts, notes)."""
    calibration_bytes, calibration_note = _calibration_bytes(
        run, dry_run=False, calibration_v2=args.calibration_v2,
        calibration_v1=CALIBRATION_V1_PATH,
    )
    profile, artifacts, notes = build_profile(
        run["base_scenario"],
        run["strategy"],
        run["run_id"],
        base_profile=base_profile,
        full_catalog=full_catalog,
        generation_options=generation_options,
        recipe=recipe,
        calibration_bytes=calibration_bytes,
        calibration_note=calibration_note,
        layout=run["layout"],
        adaptive=run["adaptive"],
        score_mode=run["score_mode"],
        expected_turns=run["expected_turns"],
        max_assembled_override=run["max_assembled_override"],
        tensor_rank_weights=run["tensor_rank_weights"],
        prefix=args.prefix,
        use_native=True,
        base_pp_budgets=base_pp_budgets,
    )
    profile_dir = Path(args.profile_dir) / run["run_id"]
    write_profile(profile_dir, profile, artifacts)
    return profile_dir, profile, artifacts, notes


# ---------------------------------------------------------------------------
# Evidence extraction
# ---------------------------------------------------------------------------


def _marker_fields(line: str, marker: str) -> dict:
    return dict(re.findall(r"([A-Za-z_][A-Za-z0-9_]*)=([^\s]+)", line[line.index(marker):]))


def parse_requester_statistics(path: Path) -> list:
    turns = []
    if not path.is_file():
        return turns
    for line in path.read_text(errors="replace").splitlines():
        if not line.strip():
            continue
        try:
            row = json.loads(line)
        except json.JSONDecodeError:
            continue
        row_type = row.get("type")
        if row_type == "request":
            start = row.get("startedSteadyNs")
            finish = row.get("finishedSteadyNs")
            wall = None if start is None or finish is None else (finish - start) / 1e6
            turns.append(
                {
                    "turn": row.get("turn"),
                    "completed": row.get("completed"),
                    "wall_ms": wall,
                    "requestId": row.get("requestId"),
                    "planDigest": row.get("planDigest"),
                    "observedEvents": row.get("observedEvents"),
                }
            )
        elif row_type == "workload-request":
            turns.append(
                {
                    "turn": row.get("requestIndex"),
                    "completed": bool(row.get("responseStatus")),
                    "wall_ms": row.get("elapsedMs"),
                    "requestId": row.get("requestId"),
                    "planDigest": row.get("planDigest"),
                    "observedEvents": None,
                }
            )
    return turns


def parse_planning_evidence(requester_log: Path) -> dict:
    """Extract plan-phase durations, policy-phase planning_ms and V4 decisions.

    ``NDNSF_DI_NATIVE_PLAN_PHASE`` rows are emitted only when the deployment
    ran with timing enabled (``cluster up --timing``); ``planning_ms`` is the
    sum of the policy phases (adaptive_joint_placement, candidate_enumeration,
    candidate_role_copy, placement_and_role_validation) per request, averaged
    over requests.  Decisions come from ``NDNSF_DI_NATIVE_PLACEMENT_DECISION``
    rows and supply status/fallback_reason/wait_source/rate_source.
    """
    phases: dict[str, dict[str, float]] = {}
    decisions = []
    if requester_log.is_file():
        for line in requester_log.read_text(errors="replace").splitlines():
            if "NDNSF_DI_NATIVE_PLAN_PHASE " in line:
                fields = _marker_fields(line, "NDNSF_DI_NATIVE_PLAN_PHASE ")
                request = fields.get("requestId", "")
                phase = fields.get("phase", "")
                try:
                    duration_us = float(fields.get("duration_us", "0"))
                except ValueError:
                    continue
                totals = phases.setdefault(request, {})
                totals[phase] = totals.get(phase, 0.0) + duration_us / 1000.0
            elif "NDNSF_DI_NATIVE_PLACEMENT_DECISION " in line:
                fields = _marker_fields(line, "NDNSF_DI_NATIVE_PLACEMENT_DECISION ")
                decision = None
                if "decisionJson" in fields:
                    try:
                        decision = json.loads(fields["decisionJson"])
                    except json.JSONDecodeError:
                        decision = None
                if isinstance(decision, dict):
                    decisions.append(
                        {
                            "requestId": fields.get("requestId"),
                            "strategy": fields.get("strategy"),
                            "status": decision.get("status"),
                            "fallback_reason": decision.get("fallback_reason"),
                            "score_mode": decision.get("score_mode"),
                            "score_ms": decision.get("score_ms"),
                            "prepare_ms": decision.get("provider_prepare_ms"),
                            "edge_costs": decision.get("edge_costs", []),
                            "wait_source": decision.get("wait_source"),
                            "rate_sources": sorted(
                                {
                                    row.get("rate_source")
                                    for row in decision.get("edge_costs", [])
                                    if isinstance(row, dict) and row.get("rate_source")
                                }
                            ),
                        }
                    )
    policy_totals = []
    for phase_map in phases.values():
        total = sum(value for phase, value in phase_map.items() if phase in POLICY_PHASES)
        policy_totals.append(total)
    planning_ms = round(sum(policy_totals) / len(policy_totals), 4) if policy_totals else None
    rate_source = None
    wait_source = None
    fallback_reason = None
    for decision in decisions:
        if rate_source is None and decision.get("rate_sources"):
            rate_source = ",".join(decision["rate_sources"])
        if wait_source is None and decision.get("wait_source"):
            wait_source = str(decision["wait_source"])
        if fallback_reason is None and decision.get("fallback_reason"):
            fallback_reason = str(decision["fallback_reason"])
    return {
        "phases": phases,
        "policy_phase_totals": policy_totals,
        "planning_ms": planning_ms,
        "decisions": decisions,
        "rate_source": rate_source,
        "wait_source": wait_source,
        "fallback_reason": fallback_reason,
    }


def count_assertions(directory: Path, extra_dirs=()) -> dict:
    """Count assertion tokens across copied logs and any uncopied evidence logs."""
    counts = {token: 0 for token in ASSERTION_TOKENS}
    counts["DANGLING_RESERVATION"] = 0
    seen = set()
    for base in (directory, *extra_dirs):
        if base is None:
            continue
        base_path = Path(base)
        if not base_path.is_dir():
            continue
        for path in sorted(base_path.glob("*")):
            if (not path.is_file() or path.name in seen
                    or path.suffix not in (".log", ".json", ".jsonl")):
                continue
            seen.add(path.name)
            try:
                with path.open("r", encoding="utf-8", errors="replace") as fh:
                    for line in fh:
                        for token in counts:
                            if token in line:
                                counts[token] += line.count(token)
            except OSError:
                continue
    return counts


def copy_attempt_evidence(work_root: Path, attempt_dir: Path, state: dict) -> dict:
    """Copy bounded evidence from the prepared work root into the attempt dir."""
    attempt_dir.mkdir(parents=True, exist_ok=True)
    evidence = Path(str(state.get("evidence_root", "")))
    copied = []
    names = [
        "configuration.json",
        "operation.json",
        "requester.json",
        "requester.log",
        "controller.log",
        "authority.log",
        "requester-statistics.jsonl",
        "frozen-inputs.json",
    ]
    provider_count = int(state.get("provider_count", 0) or 0)
    for index in range(max(provider_count, 6)):
        names.extend([f"provider-{index}.log", f"provider-{index}-statistics.jsonl"])
    if evidence.is_dir():
        for name in names:
            source = evidence / name
            if source.is_file() and source.stat().st_size <= 64 * 1024 * 1024:
                shutil.copy2(source, attempt_dir / name)
                copied.append(name)
    for name in ("deployment.json", "frozen-inputs.json"):
        source = work_root / name
        if source.is_file() and not (attempt_dir / name).exists():
            shutil.copy2(source, attempt_dir / name)
            copied.append(name)
    for state_path in sorted((work_root / "state").glob("*/state.json")):
        shutil.copy2(state_path, attempt_dir / "state.json")
        copied.append("state.json")
        break
    return {"directory": str(attempt_dir), "files": sorted(set(copied))}


def _state_summary(state: dict) -> dict:
    return {
        "status": state.get("status"),
        "execution": state.get("execution"),
        "failure": state.get("failure"),
        "failure_boundary": state.get("failure_boundary"),
        "wall_seconds": state.get("wall_seconds"),
        "diagnostic_logging": state.get("diagnostic_logging"),
        "requester": state.get("requester"),
        "cleanup": state.get("cleanup"),
        "facility_cleanup": state.get("facility", {}).get("cleanup"),
        "configuration_sha256": state.get("configuration_sha256"),
        "deployment_id": state.get("deployment_id"),
    }


def _cleanup_ok(state: dict) -> bool:
    cleanup = state.get("cleanup") or []
    facility = state.get("facility", {}).get("cleanup") or []
    rows = list(cleanup) + list(facility)
    return bool(rows) and all(
        isinstance(row, dict) and not row.get("forced") and row.get("status") == "ZERO"
        for row in rows
    )


def _command_env(prefix: Path | None = None) -> dict[str, str]:
    env = dict(os.environ)
    if prefix is not None:
        lib_dir = str(Path(prefix) / "lib")
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{lib_dir}:{existing}" if existing else lib_dir
    return env


def _command(argv: list, *, timeout: float, log: Path | None = None,
             cwd: Path | None = None, env: dict | None = None) -> subprocess.CompletedProcess:
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open("wb") as output:
        try:
            return subprocess.run(
                argv, cwd=str(cwd) if cwd else None, env=env, stdout=output,
                stderr=subprocess.STDOUT, timeout=timeout, check=False)
        except subprocess.TimeoutExpired:
            output.write(f"\n{log.name} timed out after {timeout}s\n".encode())
            return subprocess.CompletedProcess(argv, 124)


# ---------------------------------------------------------------------------
# Result finalization (shared by normal and --deployment modes)
# ---------------------------------------------------------------------------


def finalize_result(result: dict, attempt_dir: Path, state: dict, state_path: Path,
                    prefix: Path, *, oracle_log: Path, work_root: Path) -> dict:
    """Attach evidence/statistics/oracle/assertions and write result.json."""
    provider_count = int(result.get("providers", 0) or 0)
    result["state"] = _state_summary(state)
    result["evidence"] = copy_attempt_evidence(Path(work_root), attempt_dir, state)
    stats_file = attempt_dir / "requester-statistics.jsonl"
    turns = parse_requester_statistics(stats_file)
    result["turns"] = turns
    wall_values = [turn["wall_ms"] for turn in turns if turn["completed"] and turn["wall_ms"] is not None]
    complete_pair = (len(wall_values) == len(turns) == 2
                     and len({t["requestId"] for t in turns if t["requestId"]}) == 2
                     and all(math.isfinite(v) and v > 0 for v in wall_values))
    result["cost_ms"] = round(sum(wall_values), 4) if complete_pair else None
    # The solver's proposal may differ from the actual Selection. Stream logs
    # from evidence_root as a fallback for provider-*.log files skipped by the
    # 64 MiB copy limit in copy_attempt_evidence.
    evidence_root = Path(str(state.get("evidence_root", ""))) if state.get("evidence_root") else None
    provider_logs = {log.name: log for log in sorted(attempt_dir.glob("provider-*.log"))}
    if evidence_root is not None and evidence_root.is_dir():
        for log in sorted(evidence_root.glob("provider-*.log")):
            provider_logs.setdefault(log.name, log)
    assignments = {}
    for _, log in sorted(provider_logs.items()):
        with log.open("r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                marker = "NDNSF_DI_NATIVE_SELECTION_ACCEPTED "
                if marker not in line:
                    continue
                fields = _marker_fields(line, marker)
                if not fields.get("planDigest") or "layerBegin" not in fields:
                    continue
                assignments.setdefault((fields.get("requestId"), fields["planDigest"]), []).append([
                    log.stem, fields["role"], int(fields["layerBegin"]),
                    int(fields["layerEnd"]), int(fields["tensorRank"])])
    result["physical_layouts"] = [
        sorted(assignments.get((t["requestId"], t["planDigest"]), [])) for t in turns]
    planning = parse_planning_evidence(attempt_dir / "requester.log")
    result["planning_ms"] = planning["planning_ms"]
    result["planning_policy_totals_ms"] = planning["policy_phase_totals"]
    result["placement_decisions"] = planning["decisions"]
    scored = {d["requestId"] for d in planning["decisions"] if d["status"] == "SCORED"
              and (not result.get("score_mode") or d["score_mode"] == result["score_mode"])
              and not d["fallback_reason"]}
    complete_pair = complete_pair and all(t["requestId"] in scored for t in turns)
    result["rate_source"] = planning["rate_source"]
    result["wait_source"] = planning["wait_source"]
    result["fallback_reason"] = planning["fallback_reason"]
    result["provider_statistics"] = {}
    for index in range(provider_count):
        path = attempt_dir / f"provider-{index}-statistics.jsonl"
        rows = []
        if path.is_file():
            for line in path.read_text(errors="replace").splitlines():
                if line.strip():
                    try:
                        rows.append(json.loads(line))
                    except json.JSONDecodeError:
                        pass
        result["provider_statistics"][f"provider-{index}"] = rows

    cleanup_ok = _cleanup_ok(state)
    result["cleanup_ok"] = cleanup_ok
    extra_dirs = (evidence_root,) if evidence_root is not None and evidence_root.is_dir() else ()
    assertions = count_assertions(attempt_dir, extra_dirs=extra_dirs)
    result["assertions"] = assertions
    assertions_ok = all(assertions[token] == 0 for token in ASSERTION_TOKENS) and (
        assertions["DANGLING_RESERVATION"] == 0
    )

    if state.get("execution") == "COMPLETE" and state.get("status") == "STOPPED":
        started = time.monotonic()
        oracle = _command(
            [
                str(prefix / "bin" / "multiturn-oracle"),
                "--deployment-state",
                str(state_path),
                "--require-multi-token",
                "--model-reference",
            ],
            timeout=600,
            log=oracle_log,
            cwd=REPO,
            env=_command_env(prefix),
        )
        result["oracle_wall_s"] = time.monotonic() - started
        result["oracle_exit"] = oracle.returncode
        result["oracle_pass"] = oracle.returncode == 0
    else:
        result["oracle_exit"] = None
        result["oracle_pass"] = False
    result["assertions_ok"] = assertions_ok
    result["status"] = (
        "COMPLETE"
        if (
            result.get("cluster_up_exit") == 0
            and complete_pair and all(result["physical_layouts"])
            and result.get("oracle_pass")
            and cleanup_ok
            and assertions_ok
        )
        else "FAILED"
    )
    if result["status"] != "COMPLETE":
        reasons = list(result.get("failure_reasons") or [])
        if not complete_pair or not all(result["physical_layouts"]):
            reasons.append("incomplete-turn-evidence")
        if result.get("cluster_up_exit") != 0:
            reasons.append("cluster-up-exit")
        if not result.get("oracle_pass"):
            reasons.append("oracle")
        if not cleanup_ok:
            reasons.append("cleanup")
        if not assertions_ok:
            reasons.append(
                "assertions:"
                + ",".join(
                    f"{token}={assertions[token]}"
                    for token in (*ASSERTION_TOKENS, "DANGLING_RESERVATION")
                    if assertions[token]
                )
            )
        if state.get("failure"):
            reasons.append(f"state:{state.get('failure')}")
        result["failure"] = result.get("failure") or ",".join(dict.fromkeys(reasons))
    result["evidence"]["files"] = sorted(set(result["evidence"]["files"]))
    write_json(attempt_dir / "result.json", result)
    return result


# ---------------------------------------------------------------------------
# Real run: one run, attempts 1..N
# ---------------------------------------------------------------------------


def _shared_model_cache(args) -> Path:
    """Return the shared prepared source cache under --source-cache-base.

    The host --model-cache is treated as an existing prepared cache: entries
    with cache-identity.json are hardlinked once into the owned cache
    under --source-cache-base so prepare-native-deployment can reuse them
    without writing to the host cache.
    """
    target = Path(args.source_cache_base) / "model-cache"
    target.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(target, 0o700)
    host = Path(args.model_cache)
    if not host.is_dir():
        return target
    for entry in host.iterdir():
        if entry.is_symlink() or not (entry / "cache-identity.json").is_file():
            continue
        destination = target / entry.name
        if destination.exists():
            if (destination.is_symlink() or not (destination / "cache-identity.json").is_file() or
                    (destination / "cache-identity.json").read_bytes() !=
                    (entry / "cache-identity.json").read_bytes()):
                raise SuiteError(f"prepared source identity mismatch: {entry.name}")
            continue
        shutil.copytree(entry, destination, copy_function=os.link)
    return target


def configure_shared_model(deployment: dict, source: Path, views: Path, initial: dict,
                           *, seed: int) -> dict:
    """Render local MiniNDN experiment controls. Native Providers own admission and reads."""
    providers = {a["id"]: a for a in deployment["actors"]
                 if a["kind"] == "provider" and not a.get("external")}
    peer_repo = ("requester_edge" in deployment and not deployment["requester"] and
                 any(a["kind"] == "repo" for a in deployment["actors"]))
    if (deployment["platform"]["kind"] != "minindn" or
            (not peer_repo and deployment["requester"].get("model_input", {}).get("mode")
             not in ("source", "stored")) or not providers or set(initial) != providers.keys()):
        raise SuiteError("shared models require a Repo deployment and each local Provider")
    prepare = set(initial.values()) == {"prepare"}
    if not prepare and not set(initial.values()) <= {"K0", "K25", "K75", "K2"}:
        raise SuiteError("use a separate seed run or establish actual assembled/resident state")
    source = source.resolve(strict=True)
    views = views.resolve()
    if source == views or source in views.parents:
        raise SuiteError("experiment views must be outside the immutable source")
    objects = {} if prepare else load_json(source / "source.json")["objects"]
    # One order per paired scene. A nearest-prefix cut never splits a bundle.
    order = sorted(objects, key=lambda name: hashlib.sha256(f"{seed}:{name}".encode()).digest())
    cumulative = [0]
    for name in order:
        cumulative.append(cumulative[-1] + objects[name]["bytes"])
    total = cumulative[-1]
    summary = {}
    for actor_id, actor in providers.items():
        if not re.fullmatch(r"[a-zA-Z0-9_-]+", actor_id):
            raise SuiteError("invalid local Provider id")
        state = initial[actor_id]
        percent = {"prepare": 0, "K0": 0, "K25": 25, "K75": 75, "K2": 100}[state]
        count = min(range(len(cumulative)), key=lambda i: abs(cumulative[i]*100 - total*percent))
        visible = "all" if state == "K2" else [objects[k]["digest"] for k in order[:count]]
        view = views / (actor_id + ".json")
        write_json(view, {"mode": "prepare" if prepare else "shared_verified",
                          "root": str(source), "visible": visible})
        actor.setdefault("parameters", {})["experiment-shared-model"] = str(view)
        summary[actor_id] = {"state": state, "visible_bytes": cumulative[count],
                             "source_bytes": total, "view_digest": sha256_digest(view.read_bytes())}
    return summary


def run_attempt(run: dict, attempt: int, args, *, base_profile: dict,
                full_catalog: dict, generation_options: dict, recipe: dict,
                base_pp_budgets: dict | None, model_cache: Path | None) -> dict:
    """Execute one run attempt: profile -> prepare -> check -> up -> oracle."""
    suite = run["suite"]
    run_id = run["run_id"]
    attempt_dir = Path(args.output) / suite / run_id / f"attempt-{attempt}"
    attempt_dir.mkdir(parents=True, exist_ok=True)
    work_root = Path(args.work_root) / suite / run_id / f"attempt-{attempt}"
    if work_root.exists():
        shutil.rmtree(work_root)
    work_root.parent.mkdir(parents=True, exist_ok=True)
    shared_cache = Path(args.source_cache_base) / f"{run_id}-a{attempt}"
    shared_cache.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(shared_cache, 0o700)
    result = {
        "schema": SCHEMA_RESULT,
        "suite": suite,
        "run_id": run_id,
        "scenario_id": run["scenario_id"],
        "strategy": run["strategy"],
        "layout": run["layout"],
        "adaptive": run["adaptive"],
        "score_mode": run["score_mode"],
        "repeat": run["repeat"],
        "attempt": attempt,
        "providers": run["providers"],
        "expected_turns": run["expected_turns"],
        "workload": run["workload"],
        "link": run["link"],
        "overrides": run["overrides"],
        "s9_ablation": run["s9_ablation"],
        "calibration": run["calibration"],
        "work_root": str(work_root),
        "shared_cache": str(shared_cache),
        "status": "PREPARING",
    }
    if not run["feasible"]:
        result.update(status="FAILED", failure="INFEASIBLE_PROVIDER_COUNT",
                      failure_reasons=["infeasible-provider-count"],
                      infeasible_reason=run["infeasible_reason"])
        write_json(attempt_dir / "result.json", result)
        shutil.rmtree(work_root, ignore_errors=True)
        return result
    try:
        profile_dir, profile, artifacts, notes = prepare_run_inputs(
            run, args, base_profile=base_profile, full_catalog=full_catalog,
            generation_options=generation_options, recipe=recipe,
            base_pp_budgets=base_pp_budgets,
        )
    except SuiteError as error:
        result.update(status="FAILED", failure=f"profile: {error}",
                      failure_reasons=["profile"])
        write_json(attempt_dir / "result.json", result)
        shutil.rmtree(work_root, ignore_errors=True)
        return result
    result["profile"] = str(profile_dir / "profile.json")
    result["profile_notes"] = notes
    result["input_digest"] = sha256_digest(canonical_json(
        [t["input_tokens"] for t in profile["fixture"]["turns"]]).encode())
    result["unsupported_scenario_fields"] = [
        "cpu_throttled_ratio", "queue_depth", "estimated_wait_ms", "residency",
    ]
    if run["s9_ablation"]:
        realization = S9_OVERRIDE_REALIZATION.get(run["s9_ablation"], {})
        result["s9_ablation"] = run["s9_ablation"]
        result["realized_overrides"] = {
            "applied": realization.get("applied", []),
            "runtime_observed": realization.get("runtime_observed", []),
        }
    result["namespace"] = f"/spec295/{run_id}"
    prepare_log = attempt_dir / "prepare.log"
    check_log = attempt_dir / "cluster-check.log"
    up_log = attempt_dir / "cluster-up.log"
    oracle_log = attempt_dir / "oracle.log"
    started = time.monotonic()
    prepare = _command(
        [
            sys.executable,
            str(REPO / "Experiments" / "prepare-native-deployment.py"),
            "--local-profile-file",
            str(profile_dir / "profile.json"),
            "--prefix",
            str(args.prefix),
            "--asset-manifest",
            str(args.asset_manifest),
            "--model-cache-dir",
            str(model_cache),
            "--work-root",
            str(work_root),
            "--namespace",
            result["namespace"],
            "--ack-timeout-ms",
            "5000",
            "--offline",
        ],
        timeout=900,
        log=prepare_log,
        cwd=REPO,
        env=_command_env(Path(args.prefix)),
    )
    result["prepare_wall_s"] = time.monotonic() - started
    result["prepare_exit"] = prepare.returncode
    if prepare.returncode != 0:
        result.update(status="FAILED", failure="prepare", failure_reasons=["prepare"])
        write_json(attempt_dir / "result.json", result)
        shutil.rmtree(work_root, ignore_errors=True)
        return result
    deployment_path = work_root / "deployment.json"
    try:
        deployment = load_json(deployment_path)
        deployment["storage"]["cache_root"] = str(shared_cache)
        write_json(deployment_path, deployment)
    except Exception as error:  # noqa: BLE001 - report the exact patch failure
        result.update(status="FAILED", failure=f"deployment-patch: {error}",
                      failure_reasons=["deployment-patch"])
        write_json(attempt_dir / "result.json", result)
        shutil.rmtree(work_root, ignore_errors=True)
        return result
    result["provider_resources"] = deployment_provider_resources(deployment)
    result["deployment_id"] = deployment.get("deployment_id")
    result["configuration_sha256"] = hashlib.sha256(deployment_path.read_bytes()).hexdigest()
    result["topology_sha256"] = deployment.get("platform", {}).get("topology_sha256")
    result["catalog_digest"] = (
        deployment.get("requester", {}).get("catalog", {}).get("model", {}).get("content_digest")
    )
    started = time.monotonic()
    check = _command(
        [str(args.prefix / "bin" / "ndnsf-di"), "cluster", "check", "--config", str(deployment_path)],
        timeout=300,
        log=check_log,
        cwd=REPO,
        env=_command_env(Path(args.prefix)),
    )
    result["check_wall_s"] = time.monotonic() - started
    result["check_exit"] = check.returncode
    if check.returncode != 0:
        result.update(status="FAILED", failure="cluster-check", failure_reasons=["cluster-check"])
        write_json(attempt_dir / "result.json", result)
        shutil.rmtree(work_root, ignore_errors=True)
        return result
    result["status"] = "RUNNING"
    started = time.monotonic()
    upstream = _command(
        [
            str(args.prefix / "bin" / "ndnsf-di"),
            "cluster",
            "up",
            "--config",
            str(deployment_path),
            "--timeout",
            "3600",
            "--timing",
        ],
        timeout=3700,
        log=up_log,
        cwd=REPO,
        env=_command_env(Path(args.prefix)),
    )
    result["cluster_up_wall_s"] = time.monotonic() - started
    result["cluster_up_exit"] = upstream.returncode
    if upstream.returncode == 124:
        _command([str(args.prefix / "bin" / "ndnsf-di"), "cluster", "down",
                  "--config", str(deployment_path)], timeout=180,
                 log=attempt_dir / "cluster-down.log", cwd=REPO, env=_command_env(args.prefix))
    state_candidates = sorted((work_root / "state").glob("*/state.json"))
    if not state_candidates:
        result.update(status="FAILED", failure="missing-state",
                      failure_reasons=["missing-state"])
        shutil.rmtree(work_root, ignore_errors=True)
        write_json(attempt_dir / "result.json", result)
        return result
    state_path = state_candidates[-1]
    state = load_json(state_path)
    result["provider_count"] = int(
        sum(1 for actor in load_json(work_root / "deployment.json").get("actors", [])
            if actor.get("kind") == "provider")
    ) if (work_root / "deployment.json").is_file() else run["providers"]
    result = finalize_result(result, attempt_dir, state, state_path, Path(args.prefix),
                             oracle_log=oracle_log, work_root=work_root)
    shutil.rmtree(work_root, ignore_errors=True)
    shutil.rmtree(shared_cache, ignore_errors=True)
    return result


def run_run(run: dict, args, *, force: bool = False, **context) -> dict:
    """Run all attempts for one run; resumable from an existing aggregate result."""
    suite = run["suite"]
    run_id = run["run_id"]
    run_dir = Path(args.output) / suite / run_id
    final_path = run_dir / "result.json"
    if args.resume and not force and final_path.is_file():
        try:
            old = load_json(final_path)
            if old.get("status") in ("COMPLETE", "FAILED") and old.get("attempts"):
                return old
        except (OSError, json.JSONDecodeError):
            pass
    attempts = []
    for attempt in range(1, int(args.attempts) + 1):
        result = run_attempt(run, attempt, args, **context)
        attempts.append(result)
        if result["status"] == "COMPLETE":
            break
        if not run["feasible"]:
            break
    final = dict(attempts[-1])
    final["attempts"] = [
        {"attempt": row["attempt"], "status": row["status"], "failure": row.get("failure")}
        for row in attempts
    ]
    write_json(final_path, final)
    return final


# ---------------------------------------------------------------------------
# --deployment mode
# ---------------------------------------------------------------------------


def _find_state(deployment_path: Path, work_root: Path) -> Path | None:
    """Locate the run's state.json for an explicit deployment or a work root."""
    candidates = []
    for base in (work_root, deployment_path.parent):
        candidates.extend(sorted((base / "state").glob("*/state.json")))
        if (base / "state.json").is_file():
            candidates.append(base / "state.json")
    if not candidates:
        # Deployment may have been prepared into a nested directory.
        candidates = sorted(work_root.glob("**/state/*/state.json"))
    return candidates[-1] if candidates else None


def run_deployment_mode(args) -> int:
    """Run cluster check/up/oracle against an explicit deployment; no profile build."""
    if not args.suite or args.suite == "all":
        raise SuiteError("--deployment requires an explicit --suite S1..S9")
    if not args.scenario_id and not args.all:
        raise SuiteError("--deployment requires --scenario-id ID or --all")
    deployment = Path(args.deployment).resolve()
    if not deployment.is_file():
        raise SuiteError(f"deployment not found: {deployment}")
    scenario_id = args.scenario_id or deployment.stem
    run_id = scenario_id if args.scenario_id else deployment.stem
    if args.all:
        scenario_id = scenario_id
    suite = args.suite
    attempt_dir = Path(args.output) / suite / run_id / "attempt-1"
    attempt_dir.mkdir(parents=True, exist_ok=True)
    work_root = deployment.parent
    result = {
        "schema": SCHEMA_RESULT,
        "mode": "explicit-deployment",
        "suite": suite,
        "run_id": run_id,
        "scenario_id": scenario_id,
        "deployment": str(deployment),
        "attempt": 1,
        "status": "RUNNING",
    }
    if not Path(args.prefix / "bin" / "ndnsf-di").is_file():
        raise SuiteError(f"ndnsf-di not found under {args.prefix}")
    check_log = attempt_dir / "cluster-check.log"
    up_log = attempt_dir / "cluster-up.log"
    oracle_log = attempt_dir / "oracle.log"
    check = _command(
        [str(args.prefix / "bin" / "ndnsf-di"), "cluster", "check", "--config", str(deployment)],
        timeout=300, log=check_log, cwd=REPO, env=_command_env(Path(args.prefix)),
    )
    result["check_exit"] = check.returncode
    if check.returncode != 0:
        result.update(status="FAILED", failure="cluster-check",
                      failure_reasons=["cluster-check"])
        write_json(attempt_dir / "result.json", result)
        write_json(attempt_dir.parent / "result.json", result)
        return 1
    upstream = _command(
        [
            str(args.prefix / "bin" / "ndnsf-di"), "cluster", "up",
            "--config", str(deployment), "--timeout", "3600", "--timing",
        ],
        timeout=3700, log=up_log, cwd=REPO, env=_command_env(Path(args.prefix)),
    )
    result["cluster_up_exit"] = upstream.returncode
    state_path = _find_state(deployment, work_root)
    if state_path is None:
        result.update(status="FAILED", failure="missing-state",
                      failure_reasons=["missing-state"])
        write_json(attempt_dir / "result.json", result)
        write_json(attempt_dir.parent / "result.json", result)
        return 1
    state = load_json(state_path)
    try:
        config = load_json(deployment)
        actors = config.get("actors", [])
        result["score_mode"] = config.get("requester", {}).get("request", {}).get("placement_score_mode")
    except (OSError, json.JSONDecodeError):
        actors = []
    result["provider_count"] = sum(1 for actor in actors if actor.get("kind") == "provider")
    result["providers"] = result["provider_count"]
    result = finalize_result(result, attempt_dir, state, state_path, Path(args.prefix),
                             oracle_log=oracle_log, work_root=work_root)
    write_json(attempt_dir.parent / "result.json", result)
    print(f"{suite}/{run_id}: {result['status']} failure={result.get('failure')}")
    return 0 if result["status"] == "COMPLETE" else 1


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Run or plan the Spec 295 Qwen3-0.6B MiniNDN Tier B suite (132 "
            "scenarios / 600 boots, including 12 S8 heldout scenarios and 50 "
            "S9 ablation runs).  --dry-run plans without launching MiniNDN."
        )
    )
    parser.add_argument("--suite", choices=("S1", "S2", "S3", "S4", "S5", "S6", "S7", "S8", "S9", "all"),
                        default="all", help="suite filter (default all)")
    parser.add_argument("--manifest", type=Path, default=DEFAULT_MANIFEST,
                        help=f"Tier B manifest (default {DEFAULT_MANIFEST})")
    parser.add_argument("--profile-dir", type=Path, default=DEFAULT_PROFILE_DIR,
                        help=f"per-run local profile directory (default {DEFAULT_PROFILE_DIR})")
    parser.add_argument("--work-root", type=Path, default=DEFAULT_WORK_ROOT,
                        help=f"per-attempt work root (default {DEFAULT_WORK_ROOT})")
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT,
                        help=f"results directory (default {DEFAULT_OUTPUT})")
    parser.add_argument("--prefix", type=Path, default=DEFAULT_PREFIX,
                        help="installed native prefix (default /usr/local)")
    parser.add_argument("--asset-manifest", type=Path, default=DEFAULT_ASSET_MANIFEST,
                        help="sealed Qwen3-0.6B INT4 asset manifest")
    parser.add_argument("--model-dir", type=Path,
                        help="prepared directory with single.json, single-catalog.json, generation.json and assets.json")
    parser.add_argument("--calibration-v2", type=Path, default=CALIBRATION_V2_PATH)
    parser.add_argument("--model-cache", type=Path, default=DEFAULT_MODEL_CACHE,
                        help="host prepared model cache (read-only source for the owned cache)")
    parser.add_argument("--source-cache-base", type=Path, default=DEFAULT_CACHE_BASE,
                        help="owned cache base for per-run source/assembly caches")
    parser.add_argument("--workers", type=int, default=1,
                        help="serial worker count; this suite supports 1 only")
    parser.add_argument("--resume", action="store_true",
                        help="skip runs whose aggregate result.json records COMPLETE or FAILED")
    parser.add_argument("--dry-run", action="store_true",
                        help="validate manifest, expand runs, build profiles in memory, write plan.json")
    parser.add_argument("--deployment", type=Path,
                        help="explicit deployment mode: run check/up/oracle without profile generation")
    parser.add_argument("--scenario-id", default=None,
                        help="restrict S1..S8 runs to one scenario id (or name a --deployment scenario)")
    parser.add_argument("--run-ids", type=Path, default=None,
                        help="optional file with one run_id per line to filter expanded runs")
    parser.add_argument("--all", action="store_true",
                        help="with --deployment: run the whole explicit deployment set")
    parser.add_argument("--attempts", type=int, default=2,
                        help="attempts per run (default 2)")
    return parser


def model_inputs(args):
    if args.model_dir:
        if args.calibration_v2 == CALIBRATION_V2_PATH:
            raise SuiteError("provide the model-specific --calibration-v2 path")
        root = args.model_dir
        return (load_json(root / "single.json"), None, load_json(root / "single-catalog.json"),
                load_json(root / "generation.json"), load_json(root / "assets.json"))
    return (load_json(BASE_PROFILE_PATH), load_json(BASE_PP_PROFILE_PATH),
            load_json(FULL_CATALOG_PATH), load_json(GENERATION_OPTIONS_PATH), load_json(RECIPE_PATH))


def dry_run(args, manifest: dict) -> int:
    suites = None if args.suite == "all" else [args.suite]
    plan = build_plan(manifest, suites=suites, scenario_id=args.scenario_id,
                      manifest_path=args.manifest)
    base_profile, base_pp, full_catalog, generation_options, recipe = model_inputs(args)
    runs = expand_runs(manifest, suites=suites, scenario_id=args.scenario_id)
    notes_by_run = {}
    profile_errors = []
    for run in runs:
        entry = next(row for row in plan["runs"] if row["run_id"] == run["run_id"])
        if not run["feasible"]:
            entry["profile_built"] = False
            entry["profile_error"] = run["infeasible_reason"]
            continue
        try:
            calibration_bytes, calibration_note = _calibration_bytes(
                run, dry_run=True, calibration_v2=args.calibration_v2,
                calibration_v1=CALIBRATION_V1_PATH,
            )
            profile, artifacts, notes = build_profile(
                run["base_scenario"],
                run["strategy"],
                run["run_id"],
                base_profile=base_profile,
                full_catalog=full_catalog,
                generation_options=generation_options,
                recipe=recipe,
                calibration_bytes=calibration_bytes,
                calibration_note=calibration_note,
                layout=run["layout"],
                adaptive=run["adaptive"],
                score_mode=run["score_mode"],
                expected_turns=run["expected_turns"],
                max_assembled_override=run["max_assembled_override"],
                tensor_rank_weights=run["tensor_rank_weights"],
                prefix=None,
                use_native=False,
                base_pp_budgets=base_pp.get("budgets") if isinstance(base_pp, dict) else None,
            )
            entry["profile_built"] = True
            entry["profile_error"] = None
            entry["catalog_source"] = next(
                (note for note in notes if note.startswith("layout=")), ""
            )
            notes_by_run[run["run_id"]] = notes
        except SuiteError as error:
            entry["profile_built"] = False
            entry["profile_error"] = str(error)
            profile_errors.append(f"{run['run_id']}: {error}")
    plan["profile_errors"] = profile_errors
    plan["calibration_v2_present"] = args.calibration_v2.is_file()
    plan["profile_notes_sample"] = dict(list(notes_by_run.items())[:1])
    output = Path(args.output)
    output.mkdir(parents=True, exist_ok=True)
    plan_path = output / "plan.json"
    write_json(plan_path, plan)
    print(
        f"DRY RUN: suite={args.suite} runs={plan['total_runs']} "
        f"feasible={plan['feasible_runs']} infeasible={len(plan['infeasible_runs'])} | "
        + " ".join(f"{suite}={count}" for suite, count in sorted(plan["runs_by_suite"].items()))
    )
    for row in plan["infeasible_runs"]:
        print(f"  INFEASIBLE {row['run_id']}: {row['reason']}")
    print(
        f"calibration-v2.json present: {plan['calibration_v2_present']} | "
        f"profiles built in memory: {sum(1 for r in plan['runs'] if r.get('profile_built'))}"
    )
    print(f"plan written: {plan_path}")
    if profile_errors:
        for error in profile_errors[:20]:
            print(f"  PROFILE ERROR: {error}", file=sys.stderr)
        return 1
    return 0


def main(argv=None) -> int:
    args = build_parser().parse_args(argv)
    if args.workers != 1:
        print("ERROR: --workers must be 1 for the Spec 295 suite", file=sys.stderr)
        return 2
    if args.attempts < 1:
        print("ERROR: --attempts must be >= 1", file=sys.stderr)
        return 2
    try:
        if args.deployment is not None:
            return run_deployment_mode(args)
        manifest = load_manifest(args.manifest)
        if args.dry_run:
            return dry_run(args, manifest)
        if os.geteuid() != 0:
            print("ERROR: real MiniNDN suite runs require root; use --dry-run to plan",
                  file=sys.stderr)
            return 2
        if not (args.prefix / "bin" / "ndnsf-di").is_file() or not (
            args.prefix / "bin" / "multiturn-oracle"
        ).is_file():
            print(
                f"ERROR: installed native prefix missing bin/ndnsf-di or "
                f"bin/multiturn-oracle under {args.prefix}",
                file=sys.stderr,
            )
            return 2
        if not args.asset_manifest.is_file():
            print(f"ERROR: asset manifest not found: {args.asset_manifest}", file=sys.stderr)
            return 2
        if not args.model_cache.is_dir():
            print(f"ERROR: model cache not found: {args.model_cache}", file=sys.stderr)
            return 2
        suites = None if args.suite == "all" else [args.suite]
        runs = expand_runs(manifest, suites=suites, scenario_id=args.scenario_id)
        if args.run_ids is not None:
            if not args.run_ids.is_file():
                print(f"ERROR: run-ids file not found: {args.run_ids}", file=sys.stderr)
                return 2
            wanted = {
                line.strip()
                for line in args.run_ids.read_text(encoding="utf-8").splitlines()
                if line.strip() and not line.strip().startswith("#")
            }
            order = [
                line.strip()
                for line in args.run_ids.read_text(encoding="utf-8").splitlines()
                if line.strip() and not line.strip().startswith("#")
            ]
            by_id = {run["run_id"]: run for run in runs if run["run_id"] in wanted}
            missing = [rid for rid in order if rid not in by_id]
            if missing:
                print(f"ERROR: unknown run_ids in {args.run_ids}: {missing[:10]}", file=sys.stderr)
                return 2
            runs = [by_id[rid] for rid in order]
        if not runs:
            print("ERROR: no runs selected", file=sys.stderr)
            return 2
        for path in (args.output, args.work_root, args.source_cache_base, args.profile_dir):
            path.mkdir(parents=True, exist_ok=True)
        base_profile, base_pp, full_catalog, generation_options, recipe = model_inputs(args)
        model_cache = _shared_model_cache(args)
        context = {
            "base_profile": base_profile,
            "full_catalog": full_catalog,
            "generation_options": generation_options,
            "recipe": recipe,
            "base_pp_budgets": base_pp.get("budgets") if isinstance(base_pp, dict) else None,
            "model_cache": model_cache,
        }
        failures = []
        for index, run in enumerate(runs, start=1):
            print(
                f"[{index}/{len(runs)}] {run['suite']}/{run['run_id']} "
                f"layout={run['layout']} strategy={run['strategy']}",
                flush=True,
            )
            result = run_run(run, args, force=False, **context)
            print(
                f"  -> {result['status']} failure={result.get('failure')} "
                f"cost_ms={result.get('cost_ms')} planning_ms={result.get('planning_ms')} "
                f"oracle_pass={result.get('oracle_pass')}",
                flush=True,
            )
            if result["status"] != "COMPLETE":
                failures.append(run["run_id"])
        print(f"completed runs={len(runs)} failures={len(failures)}: {failures}", flush=True)
        return 1 if failures else 0
    except SuiteError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
