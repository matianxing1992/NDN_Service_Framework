#!/usr/bin/env python3
"""Deterministic fixture generator for Spec 295 (Qwen3-0.6B joint placement).

Generated outputs (under Experiments/fixtures/spec295-dataset/ by default):

* ``tier-a-2000.jsonl`` -- Tier A placement-simulation dataset, exactly 2000 rows,
  schema ``ndnsf-spec295-scenario-sample-v1``.  Split is 1200 calibration /
  400 validation / 400 heldout_test (60/20/20 per suite, assigned by a seeded
  shuffle).  Every factor value listed in the Spec 295 data model appears at
  least once in every suite (stratified / Latin-hypercube-like assignment).
* ``tier-b-minindn-manifest.json`` -- Tier B MiniNDN suite manifest, schema
  ``ndnsf-spec295-tier-b-manifest-v1``: 132 scenarios across S1..S8, a
  deterministic 5+5 selection of S8 calibration/validation bases times five
  ablations (``s9_runs``, 50 runs), and a planned boot count of 600
  (550 scenario boots + 50 S9 ablation boots).
* ``calibration-v1.json`` -- ablation-only legacy CPU calibration fixture
  (schema ``ndnsf-di-cpu-calibration-v1``) used by the ``ablate-cpu-v2`` S9
  ablation.

``calibration-v2.json`` is deliberately **not** generated here: it is the
measured output of ``Experiments/calibrate_qwen06b_cpu.py`` and the manifest
records it as ``status: "pending-calibration-v2-run"`` with ``sha256: null``.

Determinism: one ``random.Random(--seed)`` stream (default 20261227) is consumed
in a fixed order.  ``--check`` regenerates the fixtures into a temporary
directory, byte-compares them with the files on disk, and re-validates all
counts/quotas/coverage, without touching the on-disk fixtures.

Workload factors (input_tokens, generated_tokens, context_tokens,
expected_turns) are sampled as an orthogonal stratified design, as required by
the Spec 295 data model; they are not conditioned on each other.  The derived
``features.input_plus_generated_exceeds_context`` flag records rows where the
requested tokens exceed the ``context_tokens`` reference so downstream scoring
can treat feasibility explicitly instead of silently dropping scenario levels.
"""

from __future__ import annotations

import argparse
import copy
import json
import math
import random
import sys
import tempfile
from pathlib import Path

SCHEMA_TIER_A = "ndnsf-spec295-scenario-sample-v1"
SCHEMA_TIER_B = "ndnsf-spec295-tier-b-manifest-v1"
SCHEMA_CALIBRATION_V1 = "ndnsf-di-cpu-calibration-v1"
SCHEMA_CALIBRATION_V2 = "ndnsf-di-cpu-calibration-v2"

DEFAULT_SEED = 20261227
REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUTPUT_DIR = REPO_ROOT / "Experiments" / "fixtures" / "spec295-dataset"

TIER_A_FILENAME = "tier-a-2000.jsonl"
TIER_B_FILENAME = "tier-b-minindn-manifest.json"
CALIBRATION_V1_FILENAME = "calibration-v1.json"
CALIBRATION_V2_FILENAME = "calibration-v2.json"

# ---------------------------------------------------------------------------
# Tier A factors
# ---------------------------------------------------------------------------

SUITE_COUNTS = [
    ("S1", 400),
    ("S2", 200),
    ("S3", 300),
    ("S4", 300),
    ("S5", 200),
    ("S6", 200),
    ("S7", 100),
    ("S8", 300),
]
TIER_A_TOTAL = 2000

STRATEGIES = [
    "single",
    "pp-equal",
    "pp-2",
    "pp-3",
    "pp-4",
    "tp-2-sym",
    "tp-2-asym",
    "hybrid",
    "v4-legacy",
    "spec295-joint",
]

PROVIDER_COUNT_WEIGHTS = [(2, 0.45), (3, 0.30), (4, 0.20), (6, 0.05)]
TOPOLOGIES = ["star", "chain", "tree", "dumbbell", "asymmetric", "near-far"]
INPUT_TOKENS = [16, 24, 64, 128, 256]
GENERATED_TOKENS = [8, 32, 64, 128]
CONTEXT_TOKENS = [128, 512, 1024]
EXPECTED_TURNS = [1, 2, 5, 10]
BANDWIDTHS_MBPS = [1000, 200, 50, 10, 5, 2]
DELAYS_MS = [0.5, 2, 10, 25, 50, 100]
LOSS_PERCENT = [0, 0.01, 0.1, 0.5, 1, 2, 3]
JITTERS_MS = [0, 2, 10, 25]
ASYMMETRY_RATIOS = ["1:1", "4:1", "10:1"]
OBSERVATION_STATES = ["complete", "probe_span_goodput", "data_fetch", "expired"]

# Resource fields shared by the per-provider resource records.  Each field is
# stratified per provider column, so every value appears in every suite.
RESOURCE_FIELDS = {
    "cpu_threads": [1, 2, 4, 8],
    "cpu_millicores": [500, 1000, 2000, 4000, 8000],
    "cpu_throttled_ratio": [0.0, 0.2, 0.5, 0.75],
    "host_memory_gib": [1.0, 1.3, 1.6, 2.0, 2.5, 3.5, 6.0],
    "staging_gib": [0.5, 1.0, 2.0, 4.0, 8.0],
    "disk_media": ["nvme", "ssd", "hdd"],
    "residency": ["COLD", "ASSEMBLED", "EXACT_LOADED"],
    "queue_depth": [0, 1, 2, 4],
}
MAX_PROVIDERS = 6
ESTIMATED_WAIT_BOUNDED_WEIGHT = 0.75
ESTIMATED_WAIT_MAX_MS = 3000

# ---------------------------------------------------------------------------
# Tier B plan
# ---------------------------------------------------------------------------

# suite, scenario count, core strategies, repeats, extra strategy added to
# `extra_count` calibration scenarios, extra count.
TIER_B_SUITES = [
    {
        "suite": "S1",
        "count": 24,
        "core": ["single", "pp-equal", "spec295-joint"],
        "repeats": 1,
        "extra": "tp-2-sym",
        "extra_count": 6,
    },
    {
        "suite": "S2",
        "count": 16,
        "core": ["single", "pp-equal", "spec295-joint"],
        "repeats": 1,
        "extra": "pp-3-equal",
        "extra_count": 5,
    },
    {
        "suite": "S3",
        "count": 16,
        "core": ["single", "pp-equal", "spec295-joint"],
        "repeats": 1,
        "extra": "tp-2-asym",
        "extra_count": 5,
    },
    {
        "suite": "S4",
        "count": 18,
        "core": ["single", "pp-equal", "spec295-joint"],
        "repeats": 1,
        "extra": "v4-legacy",
        "extra_count": 6,
    },
    {
        "suite": "S5",
        "count": 12,
        "core": ["single", "pp-equal", "spec295-joint"],
        "repeats": 1,
        "extra": None,
        "extra_count": 0,
    },
    {
        "suite": "S6",
        "count": 10,
        "core": ["single", "pp-equal", "spec295-joint"],
        "repeats": 1,
        "extra": None,
        "extra_count": 0,
    },
    {
        "suite": "S7",
        "count": 12,
        "core": ["single", "spec295-joint"],
        "repeats": 1,
        "extra": None,
        "extra_count": 0,
    },
    {
        "suite": "S8",
        "count": 24,
        "core": ["single", "pp-equal", "spec295-joint"],
        "repeats": 2,
        "extra": None,
        "extra_count": 0,
    },
]
TIER_B_TOTAL_SCENARIOS = 132
S8_CALIBRATION = 6
S8_VALIDATION = 6
S8_HELDOUT = 12
S8_HELDOUT_STRATEGIES = [
    "single",
    "pp-equal",
    "pp-3-equal",
    "tp-2-sym",
    "v4-legacy",
    "spec295-joint",
]
EXPECTED_BOOTS_BY_SUITE = {
    "S1": 78,
    "S2": 53,
    "S3": 53,
    "S4": 60,
    "S5": 36,
    "S6": 30,
    "S7": 24,
    "S8": 216,
}
EXPECTED_PLANNED_BOOTS = 600
EXPECTED_S9_RUNS = 50

TIER_B_TOPOLOGY_PROVIDERS = [2, 3, 4]
TIER_B_MAX_PROVIDERS = 4
TIER_B_BANDWIDTH_MBPS = [1000, 200, 50, 10]
TIER_B_DELAY_US = [500, 2000, 10000, 25000, 50000, 100000]
TIER_B_LOSS_PERCENT = [0, 0.01, 0.1, 0.5, 1, 2]
TIER_B_JITTER_US = [0, 2000, 10000, 25000]
TIER_B_INPUT_TOKENS = [16, 24, 64, 128, 256]
TIER_B_GENERATED_TOKENS = [8, 32, 64, 128]
TIER_B_EXPECTED_TURNS = [1, 2, 5, 10]
TIER_B_QUEUE_WAIT_BOUND_MS_PER_ITEM = [250, 500, 1000]
TIER_B_MAX_POLICY_MS = 2000
TIER_B_MAX_CANDIDATES = 8
TIER_B_RESOURCE_FIELDS = {
    "cpu_threads": [1, 2, 4, 8],
    "cpu_millicores": [500, 1000, 2000, 4000, 8000],
    "cpu_throttled_ratio": [0.0, 0.2, 0.5, 0.75],
    "host_memory_gib": [1.0, 1.3, 1.6, 2.0, 2.5, 3.5, 6.0],
    "staging_gib": [0.5, 1.0, 2.0, 4.0, 8.0],
    "worker_count": [1, 2, 4],
    "queue_depth": [0, 1, 2, 4],
}

# Primary layout names allowed by the Tier B schema; the value maps to a
# strategy name.  ``v4-legacy`` is a strategy but never a primary layout.
LAYOUT_FOR_STRATEGY = {
    "spec295-joint": "adaptive-joint",
    "pp-equal": "pp-equal",
    "pp-3-equal": "pp-3-equal",
    "tp-2-sym": "tp-2-sym",
    "tp-2-asym": "tp-2-asym",
    "single": "single",
}
ALLOWED_LAYOUTS = [
    "adaptive-joint",
    "pp-equal",
    "pp-3-equal",
    "tp-2-sym",
    "tp-2-asym",
    "single",
]
# Minimum Provider count a strategy's layout needs: pp-3-equal uses three
# pipeline roles; pp-equal/tp-2-*/v4-legacy need two; single and adaptive-joint
# fit one Provider.  The generator raises a scenario's Provider count to the
# maximum required by its strategies so every manifest run is feasible on its
# declared star topology (N stays within {2,3,4}).
STRATEGY_MIN_PROVIDERS = {
    "single": 1,
    "pp-equal": 2,
    "pp-3-equal": 3,
    "tp-2-sym": 2,
    "tp-2-asym": 2,
    "v4-legacy": 2,
    "spec295-joint": 1,
}
STRATEGY_FOR_LAYOUT = {v: k for k, v in LAYOUT_FOR_STRATEGY.items()}

EXPECTED_ASSERTIONS = [
    "zero BASELINE_FALLBACK",
    "zero QUEUE_WAIT_UNKNOWN",
    "zero LEASE_BINDING_MISMATCH",
    "zero PREPARED_ROLE_GRAPH_MISSING",
    "zero dangling reservations",
    "oracle pass",
]

# S9 ablations.  Each ablation is one boot per base scenario (a single
# strategy); ``ablate-joint-dp`` runs the static single/pp-equal layout
# instead of adaptive-joint, matching its "layouts single+pp-equal only,
# adaptive false" override.
S9_ABLATIONS = [
    {
        "id": "ablate-cold-capacity",
        "overrides": {"recipe": {"max_assembled_bytes": 1140850688}},
        "expected_effect": (
            "Capping recipe max_assembled_bytes at 1088 MiB removes local cold "
            "assembly of the full 3.16 GiB package, so COLD/ASSEMBLED scenarios "
            "should lose the adaptive-joint benefit and pay remote or legacy "
            "fetch cost; cost_ms should rise versus the unablated S8 run."
        ),
    },
    {
        "id": "ablate-cpu-v2",
        "overrides": {
            "calibration": "Experiments/fixtures/spec295-dataset/calibration-v1.json",
            "provider_overrides": {"cpu_throttled_ratio": 0.0},
        },
        "expected_effect": (
            "Replacing the measured v2 CPU calibration with the v1 fixture and "
            "zeroing cpu_throttled_ratio removes assembled/cold setup and "
            "throttling terms, so throttled or cold providers are mispriced and "
            "layout choice/regret degrades."
        ),
    },
    {
        "id": "ablate-network-loss-wire",
        "overrides": {"placement": {"score_mode": "request-cost"}},
        "expected_effect": (
            "Legacy request-cost scoring ignores the loss/jitter-aware network "
            "terms of request-cost-v2, so the joint strategy underweights lossy "
            "or asymmetric links and cost_ms rises on impaired scenarios."
        ),
    },
    {
        "id": "ablate-joint-dp",
        "overrides": {
            "placement": {"adaptive": False},
            "allowed_layouts": ["single", "pp-equal"],
            "strategies": ["single", "pp-equal"],
        },
        "expected_effect": (
            "Disabling adaptive joint placement and dynamic programming leaves "
            "only static single/pp-equal layouts; when parallel layouts win, "
            "cost_ms should increase relative to unablated adaptive-joint."
        ),
    },
    {
        "id": "ablate-warm-residency",
        "overrides": {
            "workload": {"expected_turns": 1},
            "provider_overrides": {"residency": "COLD"},
        },
        "expected_effect": (
            "Forcing expected_turns=1 and COLD residency removes cross-turn warm "
            "reuse, so the joint strategy's per-turn advantage over single and "
            "pp-equal should shrink or disappear."
        ),
    },
]
S9_BASE_CALIBRATION_COUNT = 5
S9_BASE_VALIDATION_COUNT = 5
S9_CALIBRATION_FIXTURE = {
    "schema": SCHEMA_CALIBRATION_V1,
    "unit": "ms",
    "threads": 1,
    "source_digest": (
        "sha256:8eb17a80e52cbf79110c881ecf0fcaa5df36304792666e0a50381333f28a6ad5"
    ),
    "precision": "float32",
    "quantization": "weight_only_int4",
    "backend": "onnxruntime-cpu",
    "cpu": "fixture-cpu",
    "max_input_tokens": 256,
    "max_context_tokens": 1024,
    "result_ms": 1.0,
    "rows": [
        {
            "degree": degree,
            "samples": 3,
            "cold_ms": 2.0,
            "warm_ms": 2.0,
            "prefill_ms_per_layer": 3.0,
            "decode_ms_per_layer": 1.0,
        }
        for degree in (1, 2, 4)
    ],
}


# ---------------------------------------------------------------------------
# Stratified sampling helpers
# ---------------------------------------------------------------------------


def _stratified(rng: random.Random, n: int, values) -> list:
    """Return a length-n list covering every value at least floor(n/k) times.

    The balanced cycle is built from a seeded permutation of the values and
    then shuffled, giving a Latin-hypercube-like marginal with no RNG
    rejection loops.
    """
    values = list(values)
    if not values:
        raise ValueError("empty value set")
    cycle = list(values)
    rng.shuffle(cycle)
    out = [cycle[i % len(cycle)] for i in range(n)]
    rng.shuffle(out)
    return out


def _weighted_stratified(rng: random.Random, n: int, weighted_values) -> list:
    """Stratified list with deterministic weighted counts (largest remainder).

    ``weighted_values`` is a sequence of ``(value, weight)`` pairs.  Only
    discrete values are supported (no None keys); use a sentinel string when
    the value itself may be None.
    """
    items = [(v, float(w)) for v, w in weighted_values]
    total = sum(w for _, w in items)
    if total <= 0:
        raise ValueError("non-positive weights")
    raw = [n * w / total for _, w in items]
    counts = [int(math.floor(x)) for x in raw]
    remainder = n - sum(counts)
    # Deterministic tie-break: larger fractional part first, then input order.
    order = sorted(range(len(items)), key=lambda i: (-(raw[i] - counts[i]), i))
    for i in order[:remainder]:
        counts[i] += 1
    out = []
    for (value, _), count in zip(items, counts):
        out.extend([value] * count)
    rng.shuffle(out)
    return out


def _wait_columns(rng: random.Random, n: int, columns: int) -> list:
    """Build per-provider-column estimated_wait_ms lists (None or 0..3000)."""
    cols = []
    for _ in range(columns):
        kinds = _weighted_stratified(
            rng,
            n,
            [
                (None, 1.0 - ESTIMATED_WAIT_BOUNDED_WEIGHT),
                ("bounded", ESTIMATED_WAIT_BOUNDED_WEIGHT),
            ],
        )
        waits = [
            None if kind is None else rng.randint(0, ESTIMATED_WAIT_MAX_MS)
            for kind in kinds
        ]
        cols.append(waits)
    return cols


# ---------------------------------------------------------------------------
# Tier A
# ---------------------------------------------------------------------------


def _build_tier_a_rows(rng: random.Random, seed: int) -> list:
    """Build the 2000 Tier A rows in scenario_id order."""
    rows = []
    next_id = 0
    for suite, n in SUITE_COUNTS:
        # Split: shuffled indices, first 60% calibration, next 20% validation,
        # remaining 20% heldout_test.
        order = list(range(n))
        rng.shuffle(order)
        n_cal = (n * 6) // 10
        n_val = (n * 2) // 10
        splits = ["heldout_test"] * n
        for rank, pos in enumerate(order):
            if rank < n_cal:
                splits[pos] = "calibration"
            elif rank < n_cal + n_val:
                splits[pos] = "validation"

        # Discrete workload/network/topology factors, stratified per suite.
        provider_count = _weighted_stratified(rng, n, PROVIDER_COUNT_WEIGHTS)
        topology = _stratified(rng, n, TOPOLOGIES)
        input_tokens = _stratified(rng, n, INPUT_TOKENS)
        generated_tokens = _stratified(rng, n, GENERATED_TOKENS)
        context_tokens = _stratified(rng, n, CONTEXT_TOKENS)
        expected_turns = _stratified(rng, n, EXPECTED_TURNS)
        bandwidth = _stratified(rng, n, BANDWIDTHS_MBPS)
        delay = _stratified(rng, n, DELAYS_MS)
        loss = _stratified(rng, n, LOSS_PERCENT)
        jitter = _stratified(rng, n, JITTERS_MS)
        asymmetry = _stratified(rng, n, ASYMMETRY_RATIOS)
        observation = _stratified(rng, n, OBSERVATION_STATES)

        # Per-provider-column resource factors.  Columns are indexed by
        # provider index; a scenario with N providers uses columns 0..N-1.
        resource_columns = {}
        for field, values in RESOURCE_FIELDS.items():
            resource_columns[field] = [
                _stratified(rng, n, values) for _ in range(MAX_PROVIDERS)
            ]
        wait_columns = _wait_columns(rng, n, MAX_PROVIDERS)

        for pos in range(n):
            scenario_id = f"tierA-{next_id + pos:04d}"
            n_providers = provider_count[pos]
            in_tok = input_tokens[pos]
            gen_tok = generated_tokens[pos]
            ctx_tok = context_tokens[pos]
            turns = expected_turns[pos]

            providers = []
            for j in range(n_providers):
                provider = {
                    field: resource_columns[field][j][pos]
                    for field in RESOURCE_FIELDS
                }
                provider["estimated_wait_ms"] = wait_columns[j][pos]
                providers.append(provider)

            anchor_count = rng.randint(2, n_providers)
            anchor_indices = sorted(rng.sample(range(n_providers), anchor_count))
            candidate_anchors = [f"p{index}" for index in anchor_indices]

            bw = bandwidth[pos]
            delay_ms = delay[pos]
            jitter_ms = jitter[pos]
            wait_known = [
                p["estimated_wait_ms"]
                for p in providers
                if p["estimated_wait_ms"] is not None
            ]
            cold_count = sum(1 for p in providers if p["residency"] == "COLD")
            assembled_count = sum(
                1 for p in providers if p["residency"] == "ASSEMBLED"
            )
            features = {
                "provider_count": n_providers,
                "total_cpu_threads": sum(p["cpu_threads"] for p in providers),
                "total_cpu_millicores": sum(
                    p["cpu_millicores"] for p in providers
                ),
                "min_host_memory_gib": min(
                    p["host_memory_gib"] for p in providers
                ),
                "max_host_memory_gib": max(
                    p["host_memory_gib"] for p in providers
                ),
                "mean_cpu_throttled_ratio": round(
                    sum(p["cpu_throttled_ratio"] for p in providers)
                    / n_providers,
                    4,
                ),
                "cold_residency_fraction": round(cold_count / n_providers, 4),
                "assembled_residency_fraction": round(
                    assembled_count / n_providers, 4
                ),
                "total_staging_gib": round(
                    sum(p["staging_gib"] for p in providers), 2
                ),
                "max_queue_depth": max(p["queue_depth"] for p in providers),
                "estimated_wait_known_count": len(wait_known),
                "max_estimated_wait_ms": max(wait_known) if wait_known else None,
                "effective_rtt_ms": round(2.0 * (delay_ms + jitter_ms / 2.0), 3),
                "bandwidth_delay_product_kib": round(
                    bw * delay_ms * 1000.0 / 8192.0, 3
                ),
                "expected_turns": turns,
                "total_requested_tokens": (in_tok + gen_tok) * turns,
                "input_plus_generated_exceeds_context": (
                    in_tok + gen_tok > ctx_tok
                ),
            }

            rows.append(
                {
                    "schema": SCHEMA_TIER_A,
                    "scenario_id": scenario_id,
                    "split": splits[pos],
                    "suite": suite,
                    "provider_count": n_providers,
                    "topology": topology[pos],
                    "workload": {
                        "input_tokens": in_tok,
                        "generated_tokens": gen_tok,
                        "context_tokens": ctx_tok,
                        "expected_turns": turns,
                    },
                    "network": {
                        "bandwidth_mbps": bw,
                        "delay_ms": delay_ms,
                        "loss_percent": loss[pos],
                        "jitter_ms": jitter_ms,
                        "asymmetry_ratio": asymmetry[pos],
                        "observation_state": observation[pos],
                    },
                    "resources": providers,
                    "strategy": "spec295-joint",
                    "strategies": list(STRATEGIES),
                    "candidate_anchors": candidate_anchors,
                    "oracle_best_strategy": None,
                    "oracle_cost_ms": None,
                    "features": features,
                }
            )
        next_id += n
    return rows


# ---------------------------------------------------------------------------
# Tier B
# ---------------------------------------------------------------------------


def _tier_b_layout_options(strategies: list) -> list:
    """Primary-layout candidates for a strategy list, in strategy order.

    Only layouts permitted by the schema are returned; ``v4-legacy`` maps to
    no primary layout and is therefore excluded.
    """
    options = []
    for strategy in strategies:
        layout = LAYOUT_FOR_STRATEGY.get(strategy)
        if layout in ALLOWED_LAYOUTS and layout not in options:
            options.append(layout)
    if not options:
        raise ValueError(f"no layout candidates for strategies {strategies!r}")
    return options


def _build_tier_b_scenarios(rng: random.Random, seed: int) -> list:
    """Build the 132 Tier B scenarios (S1..S8) in deterministic order."""
    scenarios = []
    for spec in TIER_B_SUITES:
        suite = spec["suite"]
        n = spec["count"]
        repeats = spec["repeats"]
        core = list(spec["core"])

        order = list(range(n))
        rng.shuffle(order)
        splits = ["calibration"] * n
        if suite == "S8":
            for rank, pos in enumerate(order):
                if rank < S8_CALIBRATION:
                    splits[pos] = "calibration"
                elif rank < S8_CALIBRATION + S8_VALIDATION:
                    splits[pos] = "validation"
                else:
                    splits[pos] = "heldout_test"
        else:
            # Deterministic ~20% validation slice (round half up) per suite.
            n_val = int(0.2 * n + 0.5)
            for rank, pos in enumerate(order):
                splits[pos] = "validation" if rank < n_val else "calibration"

        # Extra strategy scenarios are drawn from the calibration split so the
        # validation/heldout rows always exercise the suite's core strategies.
        extra_positions = set()
        if spec["extra"]:
            cal_positions = [i for i in range(n) if splits[i] == "calibration"]
            rng.shuffle(cal_positions)
            extra_positions = set(cal_positions[: spec["extra_count"]])

        provider_count = _stratified(rng, n, TIER_B_TOPOLOGY_PROVIDERS)
        link_bandwidth = _stratified(rng, n, TIER_B_BANDWIDTH_MBPS)
        link_delay = _stratified(rng, n, TIER_B_DELAY_US)
        link_loss = _stratified(rng, n, TIER_B_LOSS_PERCENT)
        link_jitter = _stratified(rng, n, TIER_B_JITTER_US)
        input_tokens = _stratified(rng, n, TIER_B_INPUT_TOKENS)
        generated_tokens = _stratified(rng, n, TIER_B_GENERATED_TOKENS)
        expected_turns = _stratified(rng, n, TIER_B_EXPECTED_TURNS)
        queue_wait_bound = _stratified(
            rng, n, TIER_B_QUEUE_WAIT_BOUND_MS_PER_ITEM
        )

        resource_columns = {}
        for field, values in TIER_B_RESOURCE_FIELDS.items():
            resource_columns[field] = [
                _stratified(rng, n, values) for _ in range(TIER_B_MAX_PROVIDERS)
            ]
        wait_columns = _wait_columns(rng, n, TIER_B_MAX_PROVIDERS)

        for pos in range(n):
            scenario_id = f"{suite}-{pos:02d}"
            n_providers = provider_count[pos]
            split = splits[pos]
            strategies = list(core)
            if pos in extra_positions:
                strategies.append(spec["extra"])
            if suite == "S8" and split == "heldout_test":
                strategies = list(S8_HELDOUT_STRATEGIES)
            layout_options = _tier_b_layout_options(strategies)
            layout = layout_options[pos % len(layout_options)]
            # Every run of the scenario must fit its star topology: raise the
            # Provider count to the largest role count any strategy needs.
            required = max(STRATEGY_MIN_PROVIDERS[s] for s in strategies)
            if n_providers < required:
                n_providers = required

            providers = []
            for j in range(n_providers):
                provider = {
                    field: resource_columns[field][j][pos]
                    for field in TIER_B_RESOURCE_FIELDS
                }
                provider["estimated_wait_ms"] = wait_columns[j][pos]
                providers.append(provider)

            turns = expected_turns[pos]
            scenario = {
                "scenario_id": scenario_id,
                "suite": suite,
                "split": split,
                "topology": {
                    "kind": "star",
                    "providers": n_providers,
                    "link": {
                        "bandwidth_mbps": link_bandwidth[pos],
                        "delay_us": link_delay[pos],
                        "loss_percent": link_loss[pos],
                        "jitter_us": link_jitter[pos],
                    },
                },
                "providers": providers,
                "workload": {
                    "input_tokens": input_tokens[pos],
                    "generated_tokens": generated_tokens[pos],
                    "expected_turns": turns,
                },
                "placement": {
                    "score_mode": "request-cost-v2",
                    "max_policy_ms": TIER_B_MAX_POLICY_MS,
                    "expected_turns": turns,
                    "queue_wait_bound_ms_per_item": queue_wait_bound[pos],
                    "max_candidates": TIER_B_MAX_CANDIDATES,
                    "adaptive": True,
                    "calibration": CALIBRATION_V2_FILENAME,
                },
                "layout": layout,
                "strategies": strategies,
                "repeats": repeats,
                "expected_assertions": list(EXPECTED_ASSERTIONS),
            }
            if suite == "S8" and split == "heldout_test":
                scenario["heldout"] = True
            scenarios.append(scenario)
    return scenarios


def _build_s9_runs(rng: random.Random, scenarios: list) -> list:
    """Select 10 S8 calibration/validation bases (5+5) and expand 5 ablations."""
    cal_ids = [
        s["scenario_id"]
        for s in scenarios
        if s["suite"] == "S8" and s["split"] == "calibration"
    ]
    val_ids = [
        s["scenario_id"]
        for s in scenarios
        if s["suite"] == "S8" and s["split"] == "validation"
    ]
    rng.shuffle(cal_ids)
    rng.shuffle(val_ids)
    base_ids = sorted(
        cal_ids[:S9_BASE_CALIBRATION_COUNT] + val_ids[:S9_BASE_VALIDATION_COUNT]
    )
    by_id = {s["scenario_id"]: s for s in scenarios}
    runs = []
    for base_index, base_id in enumerate(base_ids):
        base = by_id[base_id]
        for ablation in S9_ABLATIONS:
            if ablation["id"] == "ablate-joint-dp":
                # Static control only: keep the base primary layout when it is
                # already single/pp-equal, otherwise use pp-equal.
                base_layout = base["layout"]
                strategy = (
                    base_layout
                    if base_layout in ("single", "pp-equal")
                    else "pp-equal"
                )
                layout = strategy
            else:
                strategy = "spec295-joint"
                layout = "adaptive-joint"
            runs.append(
                {
                    "run_id": f"S9-{base_index:02d}-{ablation['id']}",
                    "base_scenario_id": base_id,
                    "suite": "S9",
                    "ablation": ablation["id"],
                    "layout": layout,
                    "strategy": strategy,
                    "strategies": [strategy],
                    "overrides": copy.deepcopy(ablation["overrides"]),
                    "repeats": 1,
                    "expected_effect": ablation["expected_effect"],
                    "heldout": False,
                }
            )
    return runs


def build_tier_b_manifest(scenarios: list, s9_runs: list, seed: int) -> dict:
    """Assemble the Tier B manifest with computed quotas and boot counts."""
    boots_by_suite = {}
    for suite, _ in SUITE_COUNTS:
        boots_by_suite[suite] = sum(
            len(scenario["strategies"]) * scenario["repeats"]
            for scenario in scenarios
            if scenario["suite"] == suite
        )
    s9_boots = sum(len(run["strategies"]) * run["repeats"] for run in s9_runs)
    boots_by_suite["S9"] = s9_boots
    scenario_boots = sum(boots_by_suite[s] for s, _ in SUITE_COUNTS)
    total_boots = scenario_boots + s9_boots

    counts = {"calibration": 0, "validation": 0, "heldout_test": 0}
    for scenario in scenarios:
        counts[scenario["split"]] += 1
    heldout_count = sum(1 for s in scenarios if s.get("heldout") is True)

    return {
        "schema": SCHEMA_TIER_B,
        "seed": seed,
        "generated_by": "Experiments/generate_qwen06b_spec295_dataset.py",
        "calibration": {
            "path": (
                "Experiments/fixtures/spec295-dataset/"
                + CALIBRATION_V2_FILENAME
            ),
            "schema": SCHEMA_CALIBRATION_V2,
            "sha256": None,
            "status": "pending-calibration-v2-run",
        },
        "validation": {
            "split_policy": (
                "S1-S7: seeded shuffle per suite, first round(0.2*n) scenarios "
                "are validation and the rest calibration; extra non-core "
                "strategies are added only to calibration scenarios. S8: seeded "
                "shuffle, 6 calibration + 6 validation + 12 heldout_test. "
                "heldout_test rows (S8 only) are excluded from calibration, "
                "from extra-strategy selection and from S9 ablation bases. "
                "S9 bases are 5 calibration + 5 validation S8 scenarios."
            ),
            "heldout_count": heldout_count,
            "heldout_suite": "S8",
            "counts": counts,
            "total_scenarios": len(scenarios),
            "s9_run_count": len(s9_runs),
        },
        "planned_boots": total_boots,
        "planned_boots_by_suite": boots_by_suite,
        "planned_boots_scenarios": scenario_boots,
        "planned_boots_s9": s9_boots,
        "s9_runs": s9_runs,
        "scenarios": scenarios,
    }


# ---------------------------------------------------------------------------
# Validation (used by generation self-checks and --check)
# ---------------------------------------------------------------------------


def _tier_a_factor_values(row: dict) -> dict:
    """Return the factor values present in one Tier A row."""
    providers = row["resources"]
    return {
        "provider_count": [row["provider_count"]],
        "topology": [row["topology"]],
        "input_tokens": [row["workload"]["input_tokens"]],
        "generated_tokens": [row["workload"]["generated_tokens"]],
        "context_tokens": [row["workload"]["context_tokens"]],
        "expected_turns": [row["workload"]["expected_turns"]],
        "bandwidth_mbps": [row["network"]["bandwidth_mbps"]],
        "delay_ms": [row["network"]["delay_ms"]],
        "loss_percent": [row["network"]["loss_percent"]],
        "jitter_ms": [row["network"]["jitter_ms"]],
        "asymmetry_ratio": [row["network"]["asymmetry_ratio"]],
        "observation_state": [row["network"]["observation_state"]],
        "cpu_threads": [p["cpu_threads"] for p in providers],
        "cpu_millicores": [p["cpu_millicores"] for p in providers],
        "cpu_throttled_ratio": [p["cpu_throttled_ratio"] for p in providers],
        "host_memory_gib": [p["host_memory_gib"] for p in providers],
        "staging_gib": [p["staging_gib"] for p in providers],
        "disk_media": [p["disk_media"] for p in providers],
        "residency": [p["residency"] for p in providers],
        "queue_depth": [p["queue_depth"] for p in providers],
    }


TIER_A_FACTOR_DOMAIN = {
    "provider_count": [v for v, _ in PROVIDER_COUNT_WEIGHTS],
    "topology": TOPOLOGIES,
    "input_tokens": INPUT_TOKENS,
    "generated_tokens": GENERATED_TOKENS,
    "context_tokens": CONTEXT_TOKENS,
    "expected_turns": EXPECTED_TURNS,
    "bandwidth_mbps": BANDWIDTHS_MBPS,
    "delay_ms": DELAYS_MS,
    "loss_percent": LOSS_PERCENT,
    "jitter_ms": JITTERS_MS,
    "asymmetry_ratio": ASYMMETRY_RATIOS,
    "observation_state": OBSERVATION_STATES,
    "cpu_threads": RESOURCE_FIELDS["cpu_threads"],
    "cpu_millicores": RESOURCE_FIELDS["cpu_millicores"],
    "cpu_throttled_ratio": RESOURCE_FIELDS["cpu_throttled_ratio"],
    "host_memory_gib": RESOURCE_FIELDS["host_memory_gib"],
    "staging_gib": RESOURCE_FIELDS["staging_gib"],
    "disk_media": RESOURCE_FIELDS["disk_media"],
    "residency": RESOURCE_FIELDS["residency"],
    "queue_depth": RESOURCE_FIELDS["queue_depth"],
}


def validate_tier_a(rows: list) -> list:
    """Return a list of validation error strings (empty means valid)."""
    errors = []
    if len(rows) != TIER_A_TOTAL:
        errors.append(f"Tier A row count {len(rows)} != {TIER_A_TOTAL}")
    split_counts = {"calibration": 0, "validation": 0, "heldout_test": 0}
    suite_counts = {suite: 0 for suite, _ in SUITE_COUNTS}
    suite_factor_values = {
        suite: {factor: set() for factor in TIER_A_FACTOR_DOMAIN}
        for suite, _ in SUITE_COUNTS
    }
    wait_null = {suite: 0 for suite, _ in SUITE_COUNTS}
    wait_bounded = {suite: 0 for suite, _ in SUITE_COUNTS}
    wait_out_of_range = []

    for index, row in enumerate(rows):
        if row.get("schema") != SCHEMA_TIER_A:
            errors.append(f"row {index}: bad schema {row.get('schema')!r}")
        expected_id = f"tierA-{index:04d}"
        if row.get("scenario_id") != expected_id:
            errors.append(
                f"row {index}: scenario_id {row.get('scenario_id')!r} != {expected_id!r}"
            )
        split = row.get("split")
        if split not in split_counts:
            errors.append(f"row {index}: bad split {split!r}")
        else:
            split_counts[split] += 1
        suite = row.get("suite")
        if suite not in suite_counts:
            errors.append(f"row {index}: bad suite {suite!r}")
            continue
        suite_counts[suite] += 1
        if row.get("strategy") != "spec295-joint":
            errors.append(f"row {index}: strategy must be spec295-joint")
        if row.get("strategies") != STRATEGIES:
            errors.append(f"row {index}: strategies list mismatch")
        if row.get("oracle_best_strategy") is not None:
            errors.append(f"row {index}: oracle_best_strategy must be null")
        if row.get("oracle_cost_ms") is not None:
            errors.append(f"row {index}: oracle_cost_ms must be null")
        providers = row.get("resources", [])
        if row.get("provider_count") != len(providers) or len(providers) not in (
            2,
            3,
            4,
            6,
        ):
            errors.append(
                f"row {index}: provider_count {row.get('provider_count')} vs "
                f"{len(providers)} resources"
            )
        anchors = row.get("candidate_anchors", [])
        if not (2 <= len(anchors) <= 8) or len(set(anchors)) != len(anchors):
            errors.append(f"row {index}: bad candidate_anchors {anchors!r}")
        for anchor in anchors:
            if anchor not in {f"p{j}" for j in range(len(providers))}:
                errors.append(f"row {index}: anchor {anchor!r} not a provider")
        if not isinstance(row.get("features"), dict) or not row["features"]:
            errors.append(f"row {index}: features must be a non-empty dict")
        for field, value in _tier_a_factor_values(row).items():
            suite_factor_values[suite][field].update(value)
        for provider in providers:
            wait = provider.get("estimated_wait_ms")
            if wait is None:
                wait_null[suite] += 1
            else:
                wait_bounded[suite] += 1
                if not (0 <= wait <= ESTIMATED_WAIT_MAX_MS):
                    wait_out_of_range.append((index, wait))
        if row["workload"]["input_tokens"] not in INPUT_TOKENS:
            errors.append(f"row {index}: bad input_tokens")
        if row["workload"]["generated_tokens"] not in GENERATED_TOKENS:
            errors.append(f"row {index}: bad generated_tokens")
        if row["workload"]["context_tokens"] not in CONTEXT_TOKENS:
            errors.append(f"row {index}: bad context_tokens")
        if row["workload"]["expected_turns"] not in EXPECTED_TURNS:
            errors.append(f"row {index}: bad expected_turns")

    expected_splits = {"calibration": 1200, "validation": 400, "heldout_test": 400}
    if split_counts != expected_splits:
        errors.append(f"Tier A splits {split_counts} != {expected_splits}")
    expected_suites = {suite: count for suite, count in SUITE_COUNTS}
    if suite_counts != expected_suites:
        errors.append(f"Tier A suites {suite_counts} != {expected_suites}")

    for suite, _ in SUITE_COUNTS:
        for factor, domain in TIER_A_FACTOR_DOMAIN.items():
            missing = [v for v in domain if v not in suite_factor_values[suite][factor]]
            if missing:
                errors.append(
                    f"Tier A {suite}: factor {factor} missing values {missing}"
                )
        if wait_null[suite] == 0:
            errors.append(f"Tier A {suite}: no null estimated_wait_ms samples")
        if wait_bounded[suite] == 0:
            errors.append(f"Tier A {suite}: no bounded estimated_wait_ms samples")
    if wait_out_of_range:
        errors.append(
            f"Tier A: estimated_wait_ms out of [0,{ESTIMATED_WAIT_MAX_MS}]: "
            f"{wait_out_of_range[:5]}"
        )
    return errors


def validate_tier_b(manifest: dict) -> list:
    """Return a list of validation error strings for the Tier B manifest."""
    errors = []
    if manifest.get("schema") != SCHEMA_TIER_B:
        errors.append("manifest schema mismatch")
    if manifest.get("seed") != DEFAULT_SEED and manifest.get("seed") is not None:
        # A non-default seed is allowed at generation time, only type is checked.
        if not isinstance(manifest.get("seed"), int):
            errors.append("manifest seed must be int")
    calibration = manifest.get("calibration", {})
    if calibration.get("schema") != SCHEMA_CALIBRATION_V2:
        errors.append("calibration schema mismatch")
    if calibration.get("sha256") is not None:
        errors.append("calibration.sha256 must be null until measured")
    if calibration.get("status") != "pending-calibration-v2-run":
        errors.append("calibration.status must be pending-calibration-v2-run")
    if not str(calibration.get("path", "")).endswith(CALIBRATION_V2_FILENAME):
        errors.append("calibration.path must point at calibration-v2.json")

    scenarios = manifest.get("scenarios", [])
    if len(scenarios) != TIER_B_TOTAL_SCENARIOS:
        errors.append(
            f"Tier B scenario count {len(scenarios)} != {TIER_B_TOTAL_SCENARIOS}"
        )
    suite_counts = {}
    split_counts = {"calibration": 0, "validation": 0, "heldout_test": 0}
    heldout = []
    known_ids = set()
    boots_by_suite = {suite: 0 for suite, _ in SUITE_COUNTS}
    for scenario in scenarios:
        sid = scenario.get("scenario_id")
        if sid in known_ids:
            errors.append(f"duplicate scenario_id {sid}")
        known_ids.add(sid)
        suite = scenario.get("suite")
        suite_counts[suite] = suite_counts.get(suite, 0) + 1
        split = scenario.get("split")
        if split not in split_counts:
            errors.append(f"{sid}: bad split {split!r}")
        else:
            split_counts[split] += 1
        if scenario.get("heldout") is True:
            heldout.append(sid)
            if not (suite == "S8" and split == "heldout_test"):
                errors.append(f"{sid}: heldout flag on non-heldout row")
        topo = scenario.get("topology", {})
        link = topo.get("link", {})
        if topo.get("kind") != "star":
            errors.append(f"{sid}: topology.kind must be star")
        providers = scenario.get("providers", [])
        if topo.get("providers") not in (2, 3, 4):
            errors.append(f"{sid}: topology.providers {topo.get('providers')} invalid")
        if topo.get("providers") != len(providers):
            errors.append(f"{sid}: topology.providers vs len(providers) mismatch")
        if set(link.keys()) != {
            "bandwidth_mbps",
            "delay_us",
            "loss_percent",
            "jitter_us",
        }:
            errors.append(f"{sid}: link keys mismatch")
        for provider in providers:
            if set(provider.keys()) != set(TIER_B_RESOURCE_FIELDS) | {
                "estimated_wait_ms"
            }:
                errors.append(f"{sid}: provider keys mismatch")
            wait = provider.get("estimated_wait_ms")
            if wait is not None and not (0 <= wait <= ESTIMATED_WAIT_MAX_MS):
                errors.append(f"{sid}: estimated_wait_ms out of range")
        workload = scenario.get("workload", {})
        if set(workload.keys()) != {
            "input_tokens",
            "generated_tokens",
            "expected_turns",
        }:
            errors.append(f"{sid}: workload keys mismatch")
        placement = scenario.get("placement", {})
        expected_placement_keys = {
            "score_mode",
            "max_policy_ms",
            "expected_turns",
            "queue_wait_bound_ms_per_item",
            "max_candidates",
            "adaptive",
            "calibration",
        }
        if set(placement.keys()) != expected_placement_keys:
            errors.append(f"{sid}: placement keys mismatch")
        if placement.get("score_mode") != "request-cost-v2":
            errors.append(f"{sid}: placement.score_mode")
        if placement.get("max_policy_ms") != TIER_B_MAX_POLICY_MS:
            errors.append(f"{sid}: placement.max_policy_ms")
        if placement.get("expected_turns") != workload.get("expected_turns"):
            errors.append(f"{sid}: placement.expected_turns != workload")
        if placement.get("max_candidates") != TIER_B_MAX_CANDIDATES:
            errors.append(f"{sid}: placement.max_candidates")
        if placement.get("adaptive") is not True:
            errors.append(f"{sid}: placement.adaptive must be true")
        if placement.get("calibration") != CALIBRATION_V2_FILENAME:
            errors.append(f"{sid}: placement.calibration")
        layout = scenario.get("layout")
        if layout not in ALLOWED_LAYOUTS:
            errors.append(f"{sid}: layout {layout!r} not allowed")
        strategies = scenario.get("strategies", [])
        mapped = STRATEGY_FOR_LAYOUT.get(layout)
        if mapped not in strategies:
            errors.append(f"{sid}: layout {layout} not backed by strategies")
        repeats = scenario.get("repeats")
        if repeats not in (1, 2):
            errors.append(f"{sid}: bad repeats {repeats!r}")
        if not scenario.get("expected_assertions"):
            errors.append(f"{sid}: expected_assertions empty")
        required_providers = max(
            (STRATEGY_MIN_PROVIDERS[strategy] for strategy in strategies), default=1
        )
        if int(topo.get("providers", 0)) < required_providers:
            errors.append(
                f"{sid}: topology.providers {topo.get('providers')} < "
                f"required {required_providers} for strategies {strategies}"
            )
        boots_by_suite[suite] += len(strategies) * int(repeats or 0)

        # Split policy checks.
        if suite == "S8":
            if split == "heldout_test" and scenario.get("heldout") is not True:
                errors.append(f"{sid}: S8 heldout row missing heldout:true")
            if split != "heldout_test" and scenario.get("heldout") is True:
                errors.append(f"{sid}: S8 non-heldout row has heldout:true")
        else:
            if split == "heldout_test":
                errors.append(f"{sid}: non-S8 suite cannot be heldout_test")

    expected_suite_counts = {
        "S1": 24,
        "S2": 16,
        "S3": 16,
        "S4": 18,
        "S5": 12,
        "S6": 10,
        "S7": 12,
        "S8": 24,
    }
    if suite_counts != expected_suite_counts:
        errors.append(
            f"Tier B suite counts {suite_counts} != {expected_suite_counts}"
        )
    expected_splits = {"calibration": 93, "validation": 27, "heldout_test": 12}
    if split_counts != expected_splits:
        errors.append(f"Tier B splits {split_counts} != {expected_splits}")
    if len(heldout) != S8_HELDOUT:
        errors.append(f"Tier B heldout rows {len(heldout)} != {S8_HELDOUT}")

    s8_heldout = [
        s for s in scenarios if s.get("suite") == "S8" and s.get("heldout") is True
    ]
    for scenario in s8_heldout:
        if scenario.get("strategies") != S8_HELDOUT_STRATEGIES:
            errors.append(
                f"{scenario.get('scenario_id')}: heldout strategies mismatch"
            )
        if scenario.get("repeats") != 2:
            errors.append(f"{scenario.get('scenario_id')}: heldout repeats != 2")

    # Boot accounting.
    boots = dict(boots_by_suite)
    s9_runs = manifest.get("s9_runs", [])
    s9_boots = sum(
        len(run.get("strategies", [])) * int(run.get("repeats", 0))
        for run in s9_runs
    )
    boots["S9"] = s9_boots
    if boots_by_suite != EXPECTED_BOOTS_BY_SUITE:
        errors.append(
            f"Tier B scenario boots {boots_by_suite} != {EXPECTED_BOOTS_BY_SUITE}"
        )
    if len(s9_runs) != EXPECTED_S9_RUNS:
        errors.append(f"s9_runs {len(s9_runs)} != {EXPECTED_S9_RUNS}")
    if s9_boots != EXPECTED_S9_RUNS:
        errors.append(f"s9 boots {s9_boots} != {EXPECTED_S9_RUNS}")
    if manifest.get("planned_boots") != EXPECTED_PLANNED_BOOTS:
        errors.append(
            f"planned_boots {manifest.get('planned_boots')} != "
            f"{EXPECTED_PLANNED_BOOTS}"
        )
    if manifest.get("planned_boots_by_suite") != boots:
        errors.append("planned_boots_by_suite inconsistent")
    if manifest.get("planned_boots_scenarios") != sum(EXPECTED_BOOTS_BY_SUITE.values()):
        errors.append("planned_boots_scenarios inconsistent")
    if manifest.get("planned_boots_s9") != EXPECTED_S9_RUNS:
        errors.append("planned_boots_s9 inconsistent")

    validation = manifest.get("validation", {})
    if validation.get("heldout_count") != S8_HELDOUT:
        errors.append("validation.heldout_count != 12")
    if validation.get("heldout_suite") != "S8":
        errors.append("validation.heldout_suite != S8")
    if validation.get("counts") != split_counts:
        errors.append(
            f"validation.counts {validation.get('counts')} != {split_counts}"
        )
    if validation.get("total_scenarios") != TIER_B_TOTAL_SCENARIOS:
        errors.append("validation.total_scenarios != 132")
    if validation.get("s9_run_count") != EXPECTED_S9_RUNS:
        errors.append("validation.s9_run_count != 50")

    # S9 run checks.
    s9_by_id = {s["scenario_id"]: s for s in scenarios}
    ablation_ids = [a["id"] for a in S9_ABLATIONS]
    ablation_counts = {aid: 0 for aid in ablation_ids}
    bases = set()
    seen_run_ids = set()
    for run in s9_runs:
        rid = run.get("run_id")
        if rid in seen_run_ids:
            errors.append(f"duplicate s9 run_id {rid}")
        seen_run_ids.add(rid)
        base_id = run.get("base_scenario_id")
        bases.add(base_id)
        base = s9_by_id.get(base_id)
        if base is None or base.get("suite") != "S8":
            errors.append(f"{rid}: base {base_id} is not an S8 scenario")
        elif base.get("split") not in ("calibration", "validation"):
            errors.append(f"{rid}: base {base_id} is not calibration/validation")
        elif base.get("heldout") is True:
            errors.append(f"{rid}: base {base_id} must never be heldout")
        if run.get("suite") != "S9":
            errors.append(f"{rid}: suite must be S9")
        ablation = run.get("ablation")
        if ablation not in ablation_counts:
            errors.append(f"{rid}: unknown ablation {ablation!r}")
        else:
            ablation_counts[ablation] += 1
        if run.get("repeats") != 1:
            errors.append(f"{rid}: repeats must be 1")
        if len(run.get("strategies", [])) != 1:
            errors.append(f"{rid}: must expand to exactly one strategy")
        if run.get("strategies") != [run.get("strategy")]:
            errors.append(f"{rid}: strategies must equal [strategy]")
        if run.get("layout") not in ALLOWED_LAYOUTS:
            errors.append(f"{rid}: bad layout")
        if run.get("heldout") is not False:
            errors.append(f"{rid}: heldout must be false")
        if not isinstance(run.get("overrides"), dict) or not run[
            "overrides"
        ]:
            errors.append(f"{rid}: overrides must be a non-empty dict")
        if not run.get("expected_effect"):
            errors.append(f"{rid}: expected_effect missing")
    if len(bases) != 10:
        errors.append(f"S9 bases {len(bases)} != 10")
    for aid, count in ablation_counts.items():
        if count != 10:
            errors.append(f"S9 ablation {aid}: {count} runs != 10")
    return errors


def validate_calibration_v1(calibration: dict) -> list:
    """Minimal validation of the v1 calibration fixture."""
    errors = []
    expected_keys = {
        "schema",
        "unit",
        "threads",
        "source_digest",
        "precision",
        "quantization",
        "backend",
        "cpu",
        "max_input_tokens",
        "max_context_tokens",
        "result_ms",
        "rows",
    }
    if set(calibration.keys()) != expected_keys:
        errors.append("calibration-v1 keys mismatch")
    if calibration.get("schema") != SCHEMA_CALIBRATION_V1:
        errors.append("calibration-v1 schema mismatch")
    rows = calibration.get("rows", [])
    if [row.get("degree") for row in rows] != [1, 2, 4]:
        errors.append("calibration-v1 rows must cover degrees 1,2,4")
    for row in rows:
        if set(row.keys()) != {
            "degree",
            "samples",
            "cold_ms",
            "warm_ms",
            "prefill_ms_per_layer",
            "decode_ms_per_layer",
        }:
            errors.append("calibration-v1 row keys mismatch")
    return errors


# ---------------------------------------------------------------------------
# Generation and CLI
# ---------------------------------------------------------------------------


def generate(output_dir: Path, seed: int) -> dict:
    """Generate all deterministic fixtures into ``output_dir``.

    Returns a summary dict with rows, manifest and file paths.  The RNG stream
    is a single ``random.Random(seed)`` consumed in a fixed order: Tier A
    suites first (S1..S8), then Tier B suites, then S9 base selection.
    """
    output_dir = Path(output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)
    rng = random.Random(seed)

    tier_a_rows = _build_tier_a_rows(rng, seed)
    tier_b_scenarios = _build_tier_b_scenarios(rng, seed)
    s9_runs = _build_s9_runs(rng, tier_b_scenarios)
    tier_b_manifest = build_tier_b_manifest(tier_b_scenarios, s9_runs, seed)
    calibration_v1 = copy.deepcopy(S9_CALIBRATION_FIXTURE)

    tier_a_path = output_dir / TIER_A_FILENAME
    tier_b_path = output_dir / TIER_B_FILENAME
    calibration_v1_path = output_dir / CALIBRATION_V1_FILENAME

    with tier_a_path.open("w", encoding="utf-8") as handle:
        for row in tier_a_rows:
            handle.write(
                json.dumps(row, sort_keys=False, ensure_ascii=True) + "\n"
            )
    tier_b_path.write_text(
        json.dumps(tier_b_manifest, indent=2, sort_keys=False) + "\n",
        encoding="utf-8",
    )
    calibration_v1_path.write_text(
        json.dumps(calibration_v1, indent=2, sort_keys=False) + "\n",
        encoding="utf-8",
    )
    return {
        "output_dir": output_dir,
        "tier_a_rows": tier_a_rows,
        "tier_a_path": tier_a_path,
        "tier_b_manifest": tier_b_manifest,
        "tier_b_path": tier_b_path,
        "calibration_v1": calibration_v1,
        "calibration_v1_path": calibration_v1_path,
    }


def _suite_boot_summary(manifest: dict) -> str:
    return " ".join(
        f"{suite}={boots}"
        for suite, boots in manifest["planned_boots_by_suite"].items()
    )


def print_summary(summary: dict) -> None:
    rows = summary["tier_a_rows"]
    manifest = summary["tier_b_manifest"]
    split_counts = {"calibration": 0, "validation": 0, "heldout_test": 0}
    suite_counts = {}
    for row in rows:
        split_counts[row["split"]] += 1
        suite_counts[row["suite"]] = suite_counts.get(row["suite"], 0) + 1
    print(
        "Tier A: "
        f"{len(rows)} rows | splits calibration={split_counts['calibration']} "
        f"validation={split_counts['validation']} "
        f"heldout_test={split_counts['heldout_test']} | suites "
        + " ".join(
            f"{suite}={suite_counts.get(suite, 0)}" for suite, _ in SUITE_COUNTS
        )
    )
    counts = manifest["validation"]["counts"]
    print(
        f"Tier B: {len(manifest['scenarios'])} scenarios | splits "
        f"calibration={counts['calibration']} validation={counts['validation']} "
        f"heldout_test={counts['heldout_test']} | planned_boots="
        f"{manifest['planned_boots']} ({_suite_boot_summary(manifest)}) | "
        f"s9_runs={len(manifest['s9_runs'])}"
    )


def run_check(output_dir: Path, seed: int) -> int:
    """Regenerate into a temp dir, validate and byte-compare with on-disk files."""
    output_dir = Path(output_dir)
    with tempfile.TemporaryDirectory(prefix="spec295-dataset-check-") as tmp:
        summary = generate(Path(tmp), seed)
        errors = []
        errors.extend(validate_tier_a(summary["tier_a_rows"]))
        errors.extend(validate_tier_b(summary["tier_b_manifest"]))
        errors.extend(validate_calibration_v1(summary["calibration_v1"]))

        print_summary(summary)

        generated_files = [
            TIER_A_FILENAME,
            TIER_B_FILENAME,
            CALIBRATION_V1_FILENAME,
        ]
        identical = 0
        for filename in generated_files:
            existing = output_dir / filename
            fresh = Path(tmp) / filename
            if not existing.is_file():
                errors.append(f"missing fixture on disk: {existing}")
                continue
            if existing.read_bytes() != fresh.read_bytes():
                errors.append(f"byte mismatch: {existing}")
            else:
                identical += 1
        print(
            f"Byte comparison: {identical}/{len(generated_files)} fixtures identical "
            f"to regenerated output for seed {seed}"
        )
        # calibration-v2.json is a measured artifact, not a generator output.
        if (output_dir / CALIBRATION_V2_FILENAME).exists():
            print(
                "Note: calibration-v2.json present on disk; "
                "not generated or compared by this script."
            )

        if errors:
            for error in errors:
                print(f"FAIL: {error}", file=sys.stderr)
            print("CHECK FAIL")
            return 1
        print("CHECK PASS")
        return 0


def generate_capacity_study(output_dir: Path, seed: int):
    """Pair each environment with a single bound or ordering change."""
    rng = random.Random(seed)
    output_dir.mkdir(parents=True, exist_ok=True)
    with (output_dir / "capacity.jsonl").open("w", encoding="utf-8") as stream:
        for pair in range(1000):
            n = [2, 3, 4][pair % 3]
            peers = []
            for index in range(n):
                peers.append(dict(
                    cpu_threads=4, cpu_millicores=4000,
                    cpu_throttled_ratio=rng.choice([0, .2, .5, .75]),
                    host_memory_gib=rng.choice([8, 39, 40, 41, 42, 44, 64]),
                    staging_gib=rng.choice([16, 22, 24, 32, 64]),
                    worker_count=1, queue_depth=rng.choice([0, 1]),
                    estimated_wait_ms=rng.choice([0, 250, 2000, None]),
                    residency="COLD", execution_factor=rng.uniform(.95, 1.05)))
            axis = pair % 8
            peers[0]["staging_gib"] = 32
            peers[1]["staging_gib"] = 32
            peers[0]["host_memory_gib"] = 41
            peers[1]["host_memory_gib"] = 41
            row = dict(
                schema="ndnsf-spec295-scenario-sample-v1",
                split=("calibration" if pair < 600 else "validation" if pair < 800
                       else "heldout_test"),
                suite=f"S{axis + 1}", topology="star", provider_count=n,
                workload=dict(input_tokens=4, generated_tokens=4, context_tokens=8,
                              expected_turns=rng.choice([1, 2, 5, 10])),
                network=dict(bandwidth_mbps=rng.choice([10, 100, 1000]),
                             delay_ms=rng.choice([.05, 1, 10, 50]),
                             loss_percent=rng.choice([0, .1, 1]), jitter_ms=rng.choice([0, 1, 5]),
                             asymmetry_ratio=rng.choice(["1:1", "2:1", "4:1"]),
                             observation_state="complete"), resources=peers)
            for side in range(2):
                if side:
                    if axis == 0:
                        peers[0]["host_memory_gib"] = 64
                    elif axis == 1:
                        peers[1]["host_memory_gib"] = 8
                    elif axis == 2:
                        old = peers[0]["cpu_throttled_ratio"]
                        peers[0]["cpu_throttled_ratio"] = .75 if old < .5 else 0
                    elif axis == 3:
                        peers[1]["staging_gib"] = 16
                    elif axis == 4:
                        row["network"]["bandwidth_mbps"] = 1000 if row["network"]["bandwidth_mbps"] != 1000 else 10
                    elif axis == 5:
                        peers[0]["estimated_wait_ms"] = 5000
                    elif axis == 6:
                        row["network"]["observation_state"] = "expired"
                    else:
                        peers.reverse()
                row["scenario_id"] = f"capacity-{pair:04d}-{side}"
                stream.write(json.dumps(row, separators=(",", ":")) + "\n")

    # The external ONNX inventory has 48 linear attention layers and 16 full
    # attention layers. The catalog separates head-only tensors from the
    # non-layer total using the inspected source initializer consumers.
    model = dict(layers=64, hidden=5120, vocab=248320, weight_bytes=12946796416,
                 embedding_bytes=5828163340, kv_bytes_per_token=131072,
                 activation_bytes=536870912, workspace_bytes=1073741824,
                 transient_bytes=536870912)
    scenarios = []
    for name, memory, strategies in [
        ("pilot27", [64, 8], ["single"]),
        ("reject8", [8, 8], ["spec295-joint"]),
        ("split41", [41, 41], ["spec295-joint", "pp-offset", "pp-equal", "single"]),
        ("large0", [64, 41], ["spec295-joint", "single", "pp-equal", "pp-offset"]),
        ("large1", [41, 64], ["spec295-joint", "single", "pp-equal", "pp-offset"]),
        ("only1", [8, 64], ["spec295-joint"]),
    ]:
        scenarios.append(dict(
            scenario_id=name, suite="S1", split="calibration" if name == "pilot27" else "validation",
            strategies=strategies, repeats=1, calibration_probe=name == "pilot27", input_group="q36",
            topology=dict(kind="star", providers=len(memory), link=dict(
                bandwidth_mbps=1000, delay_us=50, loss_percent=0, jitter_us=0)),
            providers=[dict(cpu_threads=4, cpu_millicores=4000, host_memory_gib=ram,
                            staging_gib=80, worker_count=1) for ram in memory],
            workload=dict(input_tokens=4, generated_tokens=4, expected_turns=2),
            placement=dict(expected_turns=2, queue_wait_bound_ms_per_item=200),
            layer_resource_profile=model))
    manifest = dict(schema="ndnsf-spec295-tier-b-manifest-v1", study="paired-capacity",
                    scenarios=scenarios, planned_boots=sum(len(s["strategies"]) for s in scenarios))
    (output_dir / "capacity-minindn.json").write_text(json.dumps(manifest, indent=2) + "\n")

    # Exercise the assembly boundaries using actual materialization on 0.6B.
    probes = []
    for cut in (1, 10, 14):
        scenario = dict(scenarios[2], scenario_id=f"assembly{cut}", assembly_probe=True,
                        input_group="q06", control_cut=cut, strategies=[
                            "pp-equal" if cut == 14 else "pp-offset"],
                        providers=[dict(p, host_memory_gib=6, staging_gib=8)
                                   for p in scenarios[2]["providers"]])
        del scenario["layer_resource_profile"]
        probes.append(scenario)
    (output_dir / "assembly-minindn.json").write_text(json.dumps(
        dict(manifest, scenarios=probes, planned_boots=len(probes)), indent=2) + "\n")


def generate_hetero_pairs(output_dir: Path, seed: int) -> None:
    """Matched simulated changes. Device speed classes are assumptions, not model names."""
    rng = random.Random(seed)
    output_dir.mkdir(parents=True, exist_ok=True)
    axes = ("vram", "compute", "cpu", "bandwidth", "delay", "queue",
            "residency", "gpu_count", "workload", "availability")
    shapes = [(4, 4), (16, 16), (32, 128), (256, 32), (512, 256), (2048, 128)]

    def peer(i, gpu):
        threads = 1 if gpu else rng.choice([1, 2, 4, 8])
        return dict(
            provider=f"/p/{i}", site="tiger" if gpu else "local",
            backend="onnxruntime-cuda" if gpu else "onnxruntime-cpu",
            device_id="cuda:0" if gpu else "cpu",
            device_memory_gib=rng.choice([10, 14, 16, 20, 23, 40]) if gpu else 0,
            total_device_memory_gib=48 if gpu else 0,
            cpu_threads=threads, cpu_millicores=threads * 1000,
            cpu_throttled_ratio=0.0, host_memory_gib=64, staging_gib=64,
            nic_mbps=10000 if gpu else 1000, worker_count=1, queue_depth=0,
            estimated_wait_ms=0, residency="COLD",
            compute_time_factor=rng.choice([0.65, 1.0, 1.6]) if gpu else 1.0,
            execution_factor=rng.uniform(0.95, 1.05))

    with (output_dir / "hetero-v2.jsonl").open("w", encoding="utf-8") as stream:
        for pair in range(2000):
            trial, axis_index = divmod(pair, len(axes))
            axis = axes[axis_index]
            split = "calibration" if trial < 120 else "validation" if trial < 160 else "heldout_test"
            peers = [peer(0, False), peer(1, True)]
            if axis not in ("gpu_count", "availability") and trial % 3:
                peers.append(peer(2, trial % 3 == 1))
            cpu, gpu = peers[:2]
            if axis in ("compute", "queue", "residency"):
                gpu["device_memory_gib"] = 40
            if axis == "vram":
                gpu["device_memory_gib"] = rng.choice([10, 16, 20])
            if axis == "compute":
                gpu["compute_time_factor"] = 0.5
            if axis == "gpu_count":
                gpu["device_memory_gib"] = rng.choice([12, 16, 20, 40])
            if axis == "availability":
                # Even pairs require an inter-site edge. Odd pairs lose the
                # only feasible single-device option when VRAM is withdrawn.
                cpu["host_memory_gib"] = 8 if trial % 2 else 40
                gpu["device_memory_gib"] = 40 if trial % 2 else 16
            net = dict(bandwidth_mbps=rng.choice([1, 10, 50, 200, 1000]),
                       delay_ms=rng.choice([0.05, 1, 20, 100, 400]),
                       loss_percent=rng.choice([0, 0.1, 1]), jitter_ms=rng.choice([0, 1, 5]),
                       asymmetry_ratio=rng.choice(["1:1", "4:1"]),
                       intra_gpu_bandwidth_mbps=rng.choice([1000, 10000]),
                       intra_gpu_delay_ms=0.05, observation_state="complete")
            if axis == "bandwidth":
                net["bandwidth_mbps"] = 1
            if axis == "delay":
                net["delay_ms"] = 0.05
            turns = rng.choice([1, 2, 5, 10])
            shape = shapes[0] if axis == "workload" else rng.choice(shapes)
            for side in range(2):
                if side:
                    if axis == "vram":
                        gpu["device_memory_gib"] = 40
                    elif axis == "compute":
                        gpu["compute_time_factor"] = 2.0
                    elif axis == "cpu":
                        cpu["cpu_throttled_ratio"] = 0.75
                    elif axis == "bandwidth":
                        net["bandwidth_mbps"] = 1000
                    elif axis == "delay":
                        net["delay_ms"] = 400
                    elif axis == "queue":
                        gpu["estimated_wait_ms"] = rng.choice([1000, 10000, 60000, 180000])
                    elif axis == "residency":
                        gpu["residency"] = "EXACT_LOADED"
                    elif axis == "gpu_count":
                        peers.append(peer(2, True))
                    elif axis == "workload":
                        shape = shapes[1 + trial % (len(shapes) - 1)]
                    elif trial % 2:
                        gpu["device_memory_gib"] = 1
                    else:
                        net["observation_state"] = "expired"
                row = dict(schema="ndnsf-spec295-hetero-scenario-v2",
                           scenario_id=f"hetero-v2-{pair:04d}-{side}", split=split, suite=axis,
                           topology="hybrid-star", provider_count=len(peers),
                           workload=dict(input_tokens=shape[0], generated_tokens=shape[1],
                                         context_tokens=sum(shape), expected_turns=turns),
                           network=net, resources=peers)
                stream.write(json.dumps(row, separators=(",", ":")) + "\n")


def generate_hetero_gpu_study(output_dir: Path, seed: int) -> None:
    """Generate 2,000 paired CPU + GPU heterogeneous 27B scenarios (1,000 pairs)."""
    rng = random.Random(seed)
    output_dir.mkdir(parents=True, exist_ok=True)
    gpu_tiers = [
        ("rtx5000-16g", 16, [10, 14, 15]),
        ("rtx6000-24g", 24, [14, 20, 23]),
        ("h100-80g", 80, [16, 22, 48, 76]),
    ]
    with (output_dir / "hetero-gpu.jsonl").open("w", encoding="utf-8") as stream:
        for pair in range(1000):
            n = [2, 3, 4][pair % 3]
            axis = pair % 8
            peers = []
            # Node 0 is always a local CPU Provider; Node 1 is always a remote GPU Provider.
            peers.append(dict(
                backend="onnxruntime-cpu", device_id="cpu",
                device_tier="cpu-host",
                device_memory_gib=0, total_device_memory_gib=0,
                cpu_threads=4, cpu_millicores=4000,
                cpu_throttled_ratio=rng.choice([0.0, 0.2, 0.5, 0.75]),
                host_memory_gib=rng.choice([8, 39, 40, 41, 42, 44, 64]),
                staging_gib=rng.choice([16, 24, 32, 64]),
                worker_count=1, queue_depth=rng.choice([0, 1]),
                estimated_wait_ms=rng.choice([0, 250, 2000]),
                residency="COLD", execution_factor=rng.uniform(0.95, 1.05)))
            tier_name, total_vram, free_choices = rng.choice(gpu_tiers)
            peers.append(dict(
                backend="onnxruntime-cuda", device_id="cuda:0",
                device_tier=tier_name,
                device_memory_gib=rng.choice(free_choices),
                total_device_memory_gib=total_vram,
                cpu_threads=1, cpu_millicores=4000,
                cpu_throttled_ratio=0.0,
                host_memory_gib=rng.choice([48, 64]),
                staging_gib=64,
                worker_count=1, queue_depth=rng.choice([0, 1]),
                estimated_wait_ms=rng.choice([0, 250, 1000]),
                residency="COLD", execution_factor=rng.uniform(0.95, 1.05)))
            for _ in range(2, n):
                if rng.random() < 0.5:
                    tn, tv, fc = rng.choice(gpu_tiers)
                    peers.append(dict(
                        backend="onnxruntime-cuda", device_id="cuda:0",
                        device_tier=tn,
                        device_memory_gib=rng.choice(fc),
                        total_device_memory_gib=tv,
                        cpu_threads=1, cpu_millicores=4000,
                        cpu_throttled_ratio=0.0,
                        host_memory_gib=64, staging_gib=64,
                        worker_count=1, queue_depth=rng.choice([0, 1]),
                        estimated_wait_ms=rng.choice([0, 250, 1000]),
                        residency="COLD", execution_factor=rng.uniform(0.95, 1.05)))
                else:
                    peers.append(dict(
                        backend="onnxruntime-cpu", device_id="cpu",
                        device_tier="cpu-host",
                        device_memory_gib=0, total_device_memory_gib=0,
                        cpu_threads=4, cpu_millicores=4000,
                        cpu_throttled_ratio=rng.choice([0.0, 0.2, 0.5, 0.75]),
                        host_memory_gib=rng.choice([8, 41, 64]),
                        staging_gib=rng.choice([16, 32, 64]),
                        worker_count=1, queue_depth=rng.choice([0, 1]),
                        estimated_wait_ms=rng.choice([0, 250, 2000]),
                        residency="COLD", execution_factor=rng.uniform(0.95, 1.05)))
            # Keep baseline node 0 staging/memory ample enough for interesting pairs.
            if axis in (0, 1, 2, 3, 4, 5):
                peers[0]["host_memory_gib"] = rng.choice([41, 64])
                peers[0]["staging_gib"] = 64
            base_row = dict(
                schema="ndnsf-spec295-hetero-scenario-v1",
                split=("calibration" if pair < 600 else "validation" if pair < 800
                       else "heldout_test"),
                suite=f"H{axis + 1}",
                topology="hybrid-star",
                provider_count=n,
                workload=dict(
                    input_tokens=4, generated_tokens=4, context_tokens=8,
                    expected_turns=rng.choice([1, 2, 5, 10])),
                network=dict(
                    bandwidth_mbps=rng.choice([10, 50, 200, 1000]),
                    delay_ms=rng.choice([0.5, 5, 20, 50, 100]),
                    loss_percent=rng.choice([0, 0.1, 1]),
                    jitter_ms=rng.choice([0, 1, 5]),
                    asymmetry_ratio=rng.choice(["1:1", "4:1"]),
                    intra_gpu_bandwidth_mbps=rng.choice([1000, 10000]),
                    intra_gpu_delay_ms=0.05,
                    observation_state="complete"),
                resources=peers)
            for side in range(2):
                row = json.loads(json.dumps(base_row))
                if side == 1:
                    rp = row["resources"]
                    rn = row["network"]
                    if axis == 0:
                        rp[1]["device_tier"] = "h100-80g"
                        rp[1]["total_device_memory_gib"] = 80
                        rp[1]["device_memory_gib"] = 76
                    elif axis == 1:
                        rp[1]["backend"] = "onnxruntime-cpu"
                        rp[1]["device_id"] = "cpu"
                        rp[1]["device_tier"] = "cpu-host"
                        rp[1]["device_memory_gib"] = 0
                        rp[1]["total_device_memory_gib"] = 0
                        rp[1]["cpu_threads"] = 4
                    elif axis == 2:
                        rn["bandwidth_mbps"] = 1000 if rn["bandwidth_mbps"] != 1000 else 10
                    elif axis == 3:
                        rn["delay_ms"] = 100 if rn["delay_ms"] < 50 else 0.5
                    elif axis == 4:
                        rp[1]["estimated_wait_ms"] = 5000
                    elif axis == 5:
                        rp[1]["residency"] = "EXACT_LOADED" if rp[1]["residency"] == "COLD" else "COLD"
                    elif axis == 6:
                        old = rp[0]["cpu_throttled_ratio"]
                        rp[0]["cpu_throttled_ratio"] = 0.75 if old < 0.5 else 0.0
                    else:
                        rp.reverse()
                row["scenario_id"] = f"hetero-{pair:04d}-{side}"
                stream.write(json.dumps(row, separators=(",", ":")) + "\n")


# Training scenes are fixtures. The native runner owns action generation and scoring.
TRAINING_SCHEMA = "ndnsf-spec295-training-v3"
TRAINING_AXES = ("ram", "vram", "queue", "compute", "material", "repo",
                 "bandwidth", "rtt", "contention", "length")


def _training_slots(rng):
    """Allocate paired perturbations first. Keep trace slots off singleton scenes."""
    axes = list(TRAINING_AXES) * 3
    single_axes = ["ram", "material", "repo"]
    for axis in single_axes:
        axes.remove(axis)
    rng.shuffle(axes)
    for dual, counts, pair_counts in [
        (False, [20, 24, 10, 14, 6, 10, 6, 8, 6, 16], [3, 4, 1, 2, 1, 1, 1, 2, 1, 2]),
        (True, [0, 16, 6, 10, 6, 10, 6, 8, 6, 12], [0, 3, 1, 2, 1, 1, 1, 1, 0, 2]),
    ]:
        remaining = []
        for n, (count, pairs) in enumerate(zip(counts, pair_counts), 1):
            for k in range(pairs):
                yield n, dual, "pair", single_axes[k] if n == 1 else axes.pop()
            remaining.extend([n] * (count - pairs * 2))
        tenth = sum(counts) // 10
        trace_count = 16 if dual else 4
        eligible = [i for i, n in enumerate(remaining) if n > 1]
        traces = set(rng.sample(eligible, trace_count))
        faults = set(rng.sample(sorted(set(range(len(remaining))) - traces), tenth))
        for i, n in enumerate(remaining):
            yield n, dual, "trace" if i in traces else "fault" if i in faults else "coverage", None


def _training_provider(rng, i, gpu):
    threads = 1 if gpu else rng.choice([1, 2, 4, 8, 16])
    vram = rng.choice([4, 8, 12, 16, 24, 40, 48, 80]) if gpu else 0
    workers = rng.choice([1, 2, 4])
    queue = rng.choice([0, 0, 0, 1, 2, 4, 8, 16])
    tier = rng.choice(["missing", "partial", "source", "assembled", "loaded"])
    begin, end = rng.choice([(0, 64), (0, 32), (32, 64)])
    return dict(provider=f"/p/{i}", backend="onnxruntime-cuda" if gpu else "onnxruntime-cpu",
                cpu_threads=threads, cpu_millicores=threads * 1000,
                cpu_throttled_ratio=0 if gpu else rng.choice([0, 0, .25, .5, .75, .9]),
                host_memory_gib=rng.choice([4, 8, 12, 16, 24, 32, 41, 48, 64, 64, 128, 256]),
                device_memory_gib=vram * rng.choice([.5, .75, 1, 1]), total_device_memory_gib=vram,
                staging_gib=rng.choice([0, 8, 16, 32, 64, 128, 512]),
                nic_mbps=rng.choice([10, 50, 100, 300, 1000, 2500, 10000]),
                disk_mib_s=rng.choice([50, 150, 500, 1500, 3000, 6000]),
                queue_depth=queue, worker_count=workers,
                estimated_wait_ms=round(math.ceil(queue / workers) * rng.uniform(100, 10000), 3),
                compute_time_factor=round(rng.uniform(.55, 1.8), 4),
                material=tier, cache_pct=(rng.choice([25, 50, 75]) if tier == "partial"
                                          else 0 if tier == "missing" else 100),
                resident_range=[begin, end] if tier in ("loaded", "assembled") else None)


def _training_scene(seed, n, dual, suite, axis, trace):
    rng = random.Random(seed)
    left = rng.choice([1, n // 2, n - 1]) if dual else n
    sites = [0] * left + [1] * (n - left)
    rng.shuffle(sites)
    if trace and dual:
        sites.remove(0)
        sites.remove(1)
        sites = [0, 1] + sites
    kind = rng.choice(["shared-bridge", "aggregation"]) if dual else "star"
    mode = rng.choice(["cpu", "gpu", "mixed", "mixed", "mixed"])
    gpus = [mode == "gpu" or (mode == "mixed" and rng.random() < .5) for _ in sites]
    if mode == "mixed" and n > 1:
        gpus[:2] = [False, True]
        rng.shuffle(gpus)
    if axis == "vram":
        gpus[0] = True
    resources = [_training_provider(rng, i, gpu) for i, gpu in enumerate(gpus)]
    # Draw a broad stratum with at least one or two provisioned hosts, alongside
    # unconstrained and deliberately capacity-starved samples.
    rich = rng.random() < .75 or suite in ("pair", "trace")
    for i, p in enumerate(resources):
        if rich and (i < 2 or rng.random() < .7):
            p.update(host_memory_gib=rng.choice([48, 64, 128, 256]),
                     staging_gib=rng.choice([32, 64, 128]))
            if gpus[i]:
                p.update(total_device_memory_gib=48, device_memory_gib=rng.choice([16, 24, 40]))
        if p["material"] in ("loaded", "assembled") and (
                p["staging_gib"] < 32 or p["host_memory_gib"] < 48 or
                (gpus[i] and p["device_memory_gib"] < 24)):
            p.update(material="source", resident_range=None)
    if suite == "pair":
        resources[0].update(host_memory_gib=64, staging_gib=64, queue_depth=0,
                            estimated_wait_ms=0, cache_pct=100, material="source",
                            resident_range=None)
        if gpus[0]:
            resources[0].update(device_memory_gib=40)
        if axis == "repo":
            resources[0].update(material="missing", cache_pct=0, nic_mbps=1000)
        if axis == "contention":
            for p in resources[:2]:
                p.update(material="missing", cache_pct=0, resident_range=None, nic_mbps=1000)
    fault = rng.choice(["capacity", "expired", "unreachable", "unstable"]) if suite == "fault" else ""
    if fault == "capacity" or (fault and n == 1):
        fault = "capacity"
        for p in resources:
            p.update(host_memory_gib=4, material="missing", cache_pct=0, resident_range=None)
    local = rng.choice([.2, 1, 3, 8, 15, 19])
    net = dict(local_ms=local, bridge_ms=rng.choice([5, 15, 30, 60, 100, 180]),
               bridge_mbps=rng.choice([5, 20, 50, 100, 500, 1000, 10000]),
               asymmetry=rng.choice([1, 1, 2, 5, 10]), slow_side=rng.choice([0, 1]),
               background=rng.choice([0, 0, .25, .5, .75, .9]),
               loss_percent=rng.choice([0, 0, .01, .1, .5, 1, 2]),
               jitter_ms=min(local / 3, rng.choice([0, .1, .5, 2, 5, 10])),
               repo_mbps=rng.choice([10, 50, 100, 400, 500, 1000, 10000]),
               user_site=rng.choice(sites), repo_site=rng.choice(sites), sites=sites,
               branches=[rng.randrange(2) for _ in sites], trace=trace)
    if axis == "repo":
        net["repo_site"] = sites[0]
    workload = dict(input_tokens=rng.choice([4, 16, 32, 128, 256, 512, 2048]),
                    generated_tokens=rng.choice([4, 16, 32, 64, 128, 256]),
                    expected_turns=rng.choice([1, 2, 5, 10]))
    return dict(schema=TRAINING_SCHEMA, seed=seed, topology=kind, provider_count=n, suite=suite,
                axis=axis, fault=fault, resources=resources, workload=workload, network=net,
                execution_factors=[round(rng.uniform(.85, 1.15), 5) for _ in sites])


def _training_conditions(row, high):
    """Apply one intervention before deriving paths. Use common random numbers within a pair."""
    p, net, w = row["resources"][0], row["network"], row["workload"]
    axis = row["axis"]
    if axis == "ram":
        p["host_memory_gib"] = 44 if high else 42
    elif axis == "vram":
        p["device_memory_gib"] = 23 if high else 21
    elif axis == "queue":
        if high:
            p.update(queue_depth=8, estimated_wait_ms=30000)
    elif axis == "compute":
        p["compute_time_factor"] = 1.8 if high else .55
    elif axis == "material" and high:
        p.update(material="loaded", resident_range=[0, 64])
    elif axis == "repo":
        net["repo_mbps"] = 1000 if high else 10
    elif axis == "bandwidth":
        p["nic_mbps"] = 10000 if high else 10
    elif axis == "rtt":
        net["local_ms"] = 15 if high else .2
        net["jitter_ms"] = 0
    elif axis == "contention":
        net["background"] = .9 if high else 0
    elif axis == "length":
        w["generated_tokens"] = 256 if high else 4
    w["context_tokens"] = w["input_tokens"] + w["generated_tokens"]
    rng = random.Random(row["seed"] ^ 295)
    sites, peers = net["sites"], row["resources"]
    paths = []
    for i, src in enumerate(peers):
        remote = sites[i] != net["repo_site"]
        src["repo_goodput_mbps"] = min(net["repo_mbps"], src["nic_mbps"],
                                       net["bridge_mbps"] if remote else 10000) * (1-net["background"])
        src["repo_rtt_ms"] = net["local_ms"] + remote * net["bridge_ms"]
        src["user_rtt_ms"] = net["local_ms"] + (sites[i] != net["user_site"]) * net["bridge_ms"]
        for j, dst in enumerate(peers):
            if i == j:
                continue
            cross = sites[i] != sites[j]
            extra = row["topology"] == "aggregation" and net["branches"][i] != net["branches"][j]
            cap = min(src["nic_mbps"], dst["nic_mbps"], net["bridge_mbps"] if cross else 10000)
            slow = (sites[i] if cross else int(i > j)) == net["slow_side"]
            rate = cap * (1-net["background"]) / (net["asymmetry"] if slow else 1)
            rtt = net["local_ms"] + cross * net["bridge_ms"] + extra * .4
            method = "SIM"
            trace = net["trace"]
            if trace and max(i, j) == 1:
                e = trace["samples"][i]
                rate, rtt, method = e["goodput_mbps"], e["round_trip_ms"], e["rate_source"]
            period = max(rng.randrange(2400, 3601), math.ceil(65536 * 8 / (10 * rate)))
            age = int(rng.random() * period)
            state = "expired" if age > 4000 else "fresh"
            if row["fault"] in ("expired", "unstable", "unreachable"):
                state = row["fault"]
            paths.append(dict(src=i, dst=j, rtt_ms=rtt, goodput_mbps=rate, method=method,
                              state=state, age_ms=age, period_ms=period,
                              factor=round(rng.uniform(.75, 1.15), 4)))
    row["paths"] = paths


def _training_stress(seed, n, suite, dual):
    """Supplement sparse resource regimes without conditioning on the winner."""
    row = _training_scene(seed, n, dual, suite, None, None)
    rng = random.Random(seed + 295)
    net = row["network"]
    net.update(local_ms=rng.choice([.2, 1, 3]), bridge_ms=rng.choice([5, 15, 30]),
               background=0, asymmetry=1, loss_percent=0, jitter_ms=0,
               bridge_mbps=rng.choice([100, 1000, 10000]))
    row["workload"].update(input_tokens=rng.choice([16, 128, 512, 2048]),
                           generated_tokens=rng.choice([16, 64, 128, 256]))
    threads = rng.choice([1, 2, 4])
    rate = rng.choice([1000, 2500, 10000])
    first = rng.randrange(n)
    for i in range(n):
        gpu = suite == "small_gpu" or (suite == "mixed_cache" and i != first)
        p = _training_provider(rng, i, gpu)
        t = 1 if gpu else threads
        p.update(host_memory_gib=64, staging_gib=64, cpu_threads=t, cpu_millicores=1000*t,
                 nic_mbps=rate, estimated_wait_ms=0, queue_depth=0, cpu_throttled_ratio=0,
                 compute_time_factor=round(rng.uniform(.9, 1.1), 4),
                 disk_mib_s=500, material="source", cache_pct=100, resident_range=None)
        if gpu:
            p.update(total_device_memory_gib=24, device_memory_gib=rng.choice([8, 10, 12, 14, 16]))
        if suite == "mixed_cache" and i == first:
            p.update(material="loaded", resident_range=rng.choice([[0, 32], [32, 64]]))
        row["resources"][i] = p
    return row


def generate_training(output, seed, trace_root, batches, stress=False):
    """Replay paired direction records without treating synthetic rows as new observations."""
    traces = []
    for k, name in enumerate(("c02", "c06", "d01", "d05", "d16")):
        record = json.loads((trace_root / name / "result.json").read_text())
        for t in record["turns"]:
            edges = sorted(t["decision"]["edge_costs"], key=lambda e: e["src_peer"])
            if (len(edges) != 2 or edges[0]["src_peer"] != edges[1]["dst_peer"] or
                    edges[1]["src_peer"] != edges[0]["dst_peer"]):
                raise ValueError("expected reciprocal trace")
            traces.append(dict(job=record["job"], request=t["requestId"], fold=k,
                               samples=[{f: e[f] for f in ("goodput_mbps", "round_trip_ms",
                                                         "rate_source", "sample_digest")}
                                        for e in edges]))
    output.mkdir(parents=True, exist_ok=True)
    rng = random.Random(seed)
    with (output / "scenes.jsonl").open("x") as out:
        for batch in range(batches):
            slots = list(_training_slots(rng))
            rng.shuffle(slots)
            trace_index = {False: 0, True: 0}
            for i, (n, dual, suite, axis) in enumerate(slots):
                trace = None
                if suite == "trace":
                    windows = [t for t in traces if (t["fold"] != 1) == dual]
                    trace = windows[trace_index[dual] % len(windows)]
                    trace_index[dual] += 1
                fold = trace["fold"] if trace else rng.randrange(5)
                group = f"g{batch:03}-{i:03}"
                base = _training_scene(rng.getrandbits(32), n, dual, suite, axis, trace)
                for side in range(2 if axis else 1):
                    row = copy.deepcopy(base)
                    row.update(group=group, scenario_id=f"{group}-{side}",
                               split=("train", "train", "train", "validation", "test")[fold])
                    _training_conditions(row, side)
                    out.write(json.dumps(row, separators=(",", ":"), allow_nan=False) + "\n")

        if stress:
            rng = random.Random(seed + 10000)
            for n in (2, 3, 4, 6, 8, 10):
                for i in range(100):
                    suite = ("fast_cpu", "small_gpu", "mixed_cache", "shared_load")[i % 4]
                    group = f"x{n:02}-{i:03}"
                    base = _training_stress(rng.getrandbits(32), n, suite, i % 4 == 3)
                    base.update(group=group, scenario_id=group, split=(
                        "train", "train", "train", "validation", "test")[i % 5])
                    if suite == "shared_load":
                        base["network"]["background"] = rng.choice([.25, .5, .75, .9])
                    _training_conditions(base, False)
                    out.write(json.dumps(base, separators=(",", ":"), allow_nan=False) + "\n")


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Generate/check Spec 295 deterministic Tier A/Tier B fixtures."
    )
    parser.add_argument(
        "--seed",
        type=int,
        default=DEFAULT_SEED,
        help=f"RNG seed (default {DEFAULT_SEED})",
    )
    parser.add_argument(
        "--output-dir",
        default=None,
        help=(
            "fixture output directory (default "
            "Experiments/fixtures/spec295-dataset relative to the repo root)"
        ),
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help=(
            "regenerate to a temp dir, validate counts/quotas/coverage, and "
            "byte-compare with existing fixtures; does not write fixtures"
        ),
    )
    parser.add_argument("--qwen27b", action="store_true",
                        help="generate a paired 27B capacity study in a separate directory")
    parser.add_argument("--hetero-gpu", action="store_true",
                        help="generate 2,000 paired CPU+GPU heterogeneous 27B scenarios")
    parser.add_argument("--hetero-v2", action="store_true",
                        help="generate 4,000 matched CPU/GPU simulation rows")
    parser.add_argument("--training-stress", action="store_true", help="add 600 stress scenes")
    parser.add_argument("--training-v3", type=Path, metavar="TRACE_ROOT",
                        help="generate training scenes with paired v14 path observations")
    parser.add_argument("--batches", type=int, default=1, help="number of 200-scene batches")
    args = parser.parse_args(argv)
    if args.training_stress and not args.training_v3:
        parser.error("--training-stress requires --training-v3")
    if args.training_v3:
        if (not args.output_dir or args.check or args.hetero_gpu or args.qwen27b
                or args.hetero_v2 or args.batches < 1):
            parser.error("--training-v3 requires a separate output directory and positive batches")
        generate_training(Path(args.output_dir), args.seed, args.training_v3, args.batches,
                          args.training_stress)
        return 0
    if args.hetero_v2:
        if not args.output_dir or args.check or args.hetero_gpu or args.qwen27b:
            parser.error("--hetero-v2 needs its own --output-dir")
        generate_hetero_pairs(Path(args.output_dir), args.seed)
        return 0
    if args.hetero_gpu:
        if not args.output_dir or args.check:
            parser.error("--hetero-gpu requires --output-dir and cannot use --check")
        generate_hetero_gpu_study(Path(args.output_dir), args.seed)
        return 0
    if args.qwen27b:
        if not args.output_dir or args.check:
            parser.error("--qwen27b requires --output-dir and cannot use --check")
        generate_capacity_study(Path(args.output_dir), args.seed)
        return 0
    if args.output_dir is None:
        output_dir = DEFAULT_OUTPUT_DIR
    else:
        output_dir = Path(args.output_dir)
        if not output_dir.is_absolute():
            output_dir = REPO_ROOT / output_dir

    if args.check:
        return run_check(output_dir, args.seed)

    summary = generate(output_dir, args.seed)
    errors = []
    errors.extend(validate_tier_a(summary["tier_a_rows"]))
    errors.extend(validate_tier_b(summary["tier_b_manifest"]))
    errors.extend(validate_calibration_v1(summary["calibration_v1"]))
    print_summary(summary)
    print(f"Wrote: {summary['tier_a_path']}")
    print(f"Wrote: {summary['tier_b_path']}")
    print(f"Wrote: {summary['calibration_v1_path']}")
    if errors:
        for error in errors:
            print(f"FAIL: {error}", file=sys.stderr)
        return 1
    print("GENERATE PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
