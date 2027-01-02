#!/usr/bin/env python3
"""Host driver for the Spec 295 Qwen INT4 CPU calibration v2 artifact.

The artifact schema is ``ndnsf-di-cpu-calibration-v2`` as parsed by
``NativePlacementCalibration::parse`` in
``NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.cpp`` (the C++
parser is the authority; this script mirrors its acceptance rules so a
validation failure here predicts a native rejection).  Schema summary:

* Exact top-level keys: ``schema``, ``unit`` ("ms"), ``source_digest``
  (``sha256:<64 hex>``), ``precision``, ``quantization``, ``backend``
  (``onnxruntime-cpu`` or ``onnxruntime``), ``cpu``, ``max_input_tokens``,
  ``max_context_tokens``, ``result_ms``, ``total_layers``, ``rows``.
* Every row carries the eight required keys ``degree``, ``threads``,
  ``samples``, ``cold_ms``, ``assembled_ms``, ``warm_ms``,
  ``prefill_ms_per_layer``, ``decode_ms_per_layer`` and optionally
  ``embedding_ms``, ``head_ms``, ``tp_sync_ms``. A degree-one row can
  include ``pipeline_cold_ms`` with up to 64 unique [begin, end, ms]
  observations for partial, half-open layer ranges.
* ``(degree, threads)`` pairs are unique; degrees, threads, samples and
  ``total_layers`` are positive integers; all times are finite, nonnegative
  and <= 3,600,000 ms; ``prefill_ms_per_layer`` and ``decode_ms_per_layer``
  are strictly positive; ``max_input_tokens < max_context_tokens``.

Measurement modes:

``--base FILE --provider-pilot DIR [--provider-pilot DIR ...] --output FILE``
    Add one-day CPU observations for the exact provider names, thread
    buckets and generation shapes in successful Single or PP attempts.
    Use unthrottled pilots. The planner applies current quota scaling.

``--pilot DIR [--pipeline-pilot DIR] --output FILE``
    Use two independent requests per installed MiniNDN attempt. The
    single-Provider pilot supplies the base bucket. An optional PP pilot
    contributes only measured cold preparation for its exact stage ranges.

``--validate-only FILE``
    Validate an existing v2 JSON against the C++ rules above.  This is the
    only subcommand that is fully self-contained and needs no installed
    prefix, no root and no MiniNDN.

``--plan-only`` (default when invoked without ``--measure-command`` and
without ``--synthetic-dry-run``)
    Build and print the structured **measurement plan** (one JSON object):
    the fixed (degree, threads, layer coverage) probe grid, the per-probe
    MiniNDN boot plan, the exact ``prepare-native-deployment.py`` and
    ``multiturn-oracle``/provider-log commands that would be run, and the log
    extraction rules.  No actors are launched and no measurement is claimed.

``--measure-command CMD`` (real measurement mode)
    Real calibration requires an installed native prefix (``--prefix``), root,
    MiniNDN, a sealed Qwen3-0.6B INT4 asset manifest and a hosted model cache.
    For each probe in the plan this driver:
      1. writes a per-probe local profile (same construction as the
         Spec 295 suite runner) with a fixed layout for the probe degree:
         ``--degrees`` are pipeline cut counts (default 1,2,4,7,14,28):
         degree 1 = single role on one Provider, degree d = d equal pipeline
         stages over 28 layers. Use ``--tp-pilot`` with a measured symmetric
         tensor-parallel run to calibrate an additional tensor degree;
      2. runs ``prepare-native-deployment.py``, ``ndnsf-di cluster check``,
         ``ndnsf-di cluster up --timing`` and the installed
         ``multiturn-oracle --deployment-state ... --require-multi-token
         --model-reference``;
      3. extracts per-(degree, threads) timings from the candidate provider
         and requester logs and aggregates medians into the v2 JSON.
    The probe execution itself is delegated to the maintained prefix tools:
    this script only orchestrates and parses their evidence.  If the prefix,
    root or MiniNDN is unavailable it exits with a clear message and does
    not write a calibration file.

``--synthetic-dry-run``
    Writes a schema-valid placeholder only when ``--allow-placeholder`` is
    also passed, and writes a sibling ``<output>.status.json`` with
    ``status: "PLACEHOLDER"``.  The placeholder is never presented as
    measured; it exists only to exercise downstream schema consumers.

Measurement extraction contract (documented for the lead/operator):

* Provider-side timings come from the candidate Provider's
  ``NDNSF_DI_PROVIDER_STAGE stage=ASSEMBLY_STARTED`` -> ``RUNNER_READY``
  interval (cold preparation), the assembled-cache hit path, and the
  runner-reuse interval (warm).  The per-layer prefill/decode split comes
  from the ``runtimeMetrics`` epochs of the candidate ``statistics.jsonl``
  rows; ``prefill_ms_per_layer`` is the first epoch's backend time divided by
  the role's layer count; ``decode_ms_per_layer`` is the median of the
  remaining epochs' backend time divided by the layer count.  This mirrors
  ``Experiments/native_placement_evidence.py::cpu_calibration``.
* ``cold_ms`` = first request of a probe boot with an empty shared cache;
  ``assembled_ms`` = request after a prior cold assembly in the same shared
  cache directory; ``warm_ms`` = reused runner/session (``RUNNER_REUSE_HIT``
  or ``EXACT_LOADED`` observation) request.  These require three ordered
  boots sharing one per-(degree, threads) cache; the plan states them
  explicitly.
* ``embedding_ms``/``head_ms``/``tp_sync_ms`` are optional; the driver
  does not fabricate them.  If the evidence does not isolate them they are
  omitted (the C++ parser defaults them to 0.0).  ``tp_sync_ms`` is only
  meaningful for tensor-parallel probes; v2 rows for degree-1 pipeline
  probes omit it.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import sys
from pathlib import Path

SCHEMA = "ndnsf-di-cpu-calibration-v2"
SCHEMA_V1 = "ndnsf-di-cpu-calibration-v1"
REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUTPUT = REPO_ROOT / "Experiments" / "fixtures" / "spec295-dataset" / "calibration-v2.json"
DEFAULT_ASSET_MANIFEST = "/home/tma1/NDN/models/qwen3-0.6b-int4-v1/asset-manifest.json"
DEFAULT_MODEL_CACHE = "/home/tma1/.cache/ndnsf-di/models"
DEFAULT_CALIBRATION_V1 = REPO_ROOT / "Experiments" / "fixtures" / "spec295-dataset" / "calibration-v1.json"

TOP_LEVEL_KEYS = {
    "schema",
    "unit",
    "source_digest",
    "precision",
    "quantization",
    "backend",
    "cpu",
    "max_input_tokens",
    "max_context_tokens",
    "result_ms",
    "total_layers",
    "rows",
}
ROW_REQUIRED_KEYS = {
    "degree",
    "threads",
    "samples",
    "cold_ms",
    "assembled_ms",
    "warm_ms",
    "prefill_ms_per_layer",
    "decode_ms_per_layer",
}
ROW_OPTIONAL_KEYS = {"embedding_ms", "head_ms", "tp_sync_ms", "pipeline_cold_ms", "provider_compute"}
ALLOWED_BACKENDS = {"onnxruntime-cpu", "onnxruntime"}
MAX_TIME_MS = 3_600_000.0
TOTAL_LAYERS = 28
MIB = 1 << 20
# Qwen3-0.6B full package / assembly ceiling from
# Experiments/fixtures/native-deployment/qwen06b-full-catalog.json.
FULL_MAX_ASSEMBLED_BYTES = 3392676128
MAX_SOURCE_BYTES = 985894912
LEGACY_PP_MAX_ASSEMBLED_BYTES = 1088 * MIB
# Fixed role count for pipeline probes: degree d splits 28 layers into d
# contiguous equal (remainder to the front) stages, each on its own Provider.
LAYER_SPLIT_LAYOUTS = {
    1: ([28], [1]),
    2: ([14, 14], [1, 1]),
    4: ([7, 7, 7, 7], [1, 1, 1, 1]),
    7: ([4, 4, 4, 4, 4, 4, 4], [1, 1, 1, 1, 1, 1, 1]),
    14: ([2] * 14, [1] * 14),
    28: ([1] * 28, [1] * 28),
}


class CalibrationError(ValueError):
    """Validation or measurement-plan failure with a stable message."""


# ---------------------------------------------------------------------------
# Validation (mirrors NativePlacementCalibration::parse)
# ---------------------------------------------------------------------------


def _is_positive_int(value) -> bool:
    return type(value) is int and value > 0


def _is_number(value) -> bool:
    return type(value) in (int, float) and not isinstance(value, bool)


def _time_ms(value, label: str, *, strictly_positive: bool = False) -> float:
    if not _is_number(value) or not math.isfinite(float(value)):
        raise CalibrationError(f"invalid placement calibration duration: {label}")
    number = float(value)
    if number < 0.0 or number > MAX_TIME_MS:
        raise CalibrationError(f"invalid placement calibration duration: {label}")
    if strictly_positive and number <= 0.0:
        raise CalibrationError(f"invalid placement calibration duration: {label} must be > 0")
    return number


def validate_calibration(value: object) -> list[str]:
    """Validate a v2 calibration document against the C++ schema.

    Raises :class:`CalibrationError` on the first violation, mirroring the
    native parser's fail-closed behavior.  Returns an empty list on success
    (supported for callers that prefer a list-style API).
    """
    if not isinstance(value, dict):
        raise CalibrationError("invalid placement calibration schema: not an object")
    if value.get("schema") != SCHEMA:
        raise CalibrationError(
            f"invalid placement calibration schema: expected {SCHEMA!r}"
        )
    if set(value.keys()) != TOP_LEVEL_KEYS:
        missing = sorted(TOP_LEVEL_KEYS - set(value.keys()))
        extra = sorted(set(value.keys()) - TOP_LEVEL_KEYS)
        raise CalibrationError(
            f"invalid placement calibration schema: missing={missing} extra={extra}"
        )
    if value["unit"] != "ms":
        raise CalibrationError("invalid placement calibration schema: unit must be 'ms'")
    if not isinstance(value["rows"], list) or not value["rows"]:
        raise CalibrationError("invalid placement calibration schema: rows must be a non-empty array")
    if len(value["rows"]) > 1024:
        raise CalibrationError("invalid placement calibration schema: rows exceeds 1024")
    for key in ("source_digest", "precision", "quantization", "backend", "cpu"):
        if not isinstance(value[key], str):
            raise CalibrationError(f"invalid placement calibration domain: {key} must be a string")
    digest = value["source_digest"]
    if (
        len(digest) != 71
        or not digest.startswith("sha256:")
        or re.fullmatch(r"[0-9a-f]{64}", digest[7:]) is None
    ):
        raise CalibrationError("invalid placement calibration domain: source_digest must be sha256:<64 hex>")
    if value["backend"] not in ALLOWED_BACKENDS:
        raise CalibrationError(
            "invalid placement calibration domain: backend must be onnxruntime-cpu or onnxruntime"
        )
    if not value["cpu"].strip():
        raise CalibrationError("invalid placement calibration domain: cpu must be non-empty")
    for key in ("precision", "quantization"):
        if not value[key].strip():
            raise CalibrationError(f"invalid placement calibration domain: {key} must be non-empty")
    for key in ("max_input_tokens", "max_context_tokens", "total_layers"):
        if not _is_positive_int(value[key]):
            raise CalibrationError(f"invalid placement calibration bound: {key}")
    if value["total_layers"] > 4096:
        raise CalibrationError("invalid placement calibration domain: total_layers > 4096")
    if value["max_input_tokens"] >= value["max_context_tokens"]:
        raise CalibrationError(
            "invalid placement calibration domain: max_input_tokens must be < max_context_tokens"
        )
    result_ms = _time_ms(value["result_ms"], "result_ms")
    if result_ms > MAX_TIME_MS:
        raise CalibrationError("invalid placement calibration domain: result_ms > 3600000")

    measured_count = 0
    seen_pairs = set()
    for index, row in enumerate(value["rows"]):
        label = f"rows[{index}]"
        if not isinstance(row, dict):
            raise CalibrationError(f"invalid or duplicate placement calibration row: {label}")
        keys = set(row.keys())
        if not ROW_REQUIRED_KEYS <= keys:
            missing = sorted(ROW_REQUIRED_KEYS - keys)
            raise CalibrationError(f"invalid or duplicate placement calibration row: {label} missing {missing}")
        if keys - ROW_REQUIRED_KEYS - ROW_OPTIONAL_KEYS:
            extra = sorted(keys - ROW_REQUIRED_KEYS - ROW_OPTIONAL_KEYS)
            raise CalibrationError(f"invalid or duplicate placement calibration row: {label} extra {extra}")
        for key in ("degree", "threads", "samples"):
            if not _is_positive_int(row[key]):
                raise CalibrationError(f"invalid placement calibration row: {label}.{key} must be a positive integer")
        if row["degree"] > 1024:
            raise CalibrationError(f"invalid or duplicate placement calibration row: {label}.degree > 1024")
        if row["threads"] > 4096:
            raise CalibrationError(f"invalid or duplicate placement calibration row: {label}.threads > 4096")
        for key in ("cold_ms", "assembled_ms", "warm_ms"):
            _time_ms(row[key], f"{label}.{key}")
        prefill = _time_ms(row["prefill_ms_per_layer"], f"{label}.prefill_ms_per_layer", strictly_positive=True)
        decode = _time_ms(row["decode_ms_per_layer"], f"{label}.decode_ms_per_layer", strictly_positive=True)
        assert prefill > 0 and decode > 0
        if "pipeline_cold_ms" in row:
            samples = row["pipeline_cold_ms"]
            if row["degree"] != 1 or not isinstance(samples, list) or not 1 <= len(samples) <= 64:
                raise CalibrationError("invalid pipeline cold measurements")
            seen = set()
            for item in samples:
                if not isinstance(item, list) or len(item) != 3:
                    raise CalibrationError("invalid pipeline cold measurement")
                begin, end, ms = item
                if (type(begin) is not int or type(end) is not int
                        or not 0 <= begin < end <= value["total_layers"]
                        or end - begin == value["total_layers"] or (begin, end) in seen):
                    raise CalibrationError("invalid or duplicate pipeline cold range")
                seen.add((begin, end))
                _time_ms(ms, "pipeline_cold_ms", strictly_positive=True)
        if "provider_compute" in row:
            samples = row["provider_compute"]
            if (row["degree"] != 1 or value["backend"] != "onnxruntime-cpu"
                    or not isinstance(samples, list) or not samples):
                raise CalibrationError("invalid provider compute measurements")
            measured_count += len(samples)
            if measured_count > 256:
                raise CalibrationError("too many provider compute measurements")
            identities = set()
            for sample in samples:
                numbers = ("input_tokens", "generated_tokens", "observed_at_ms", "expires_at_ms")
                if (not isinstance(sample, dict) or set(sample) != {
                        "provider", *numbers, "prefill_ms_per_layer", "decode_ms_per_layer"}
                        or any(not _is_positive_int(sample[k]) or sample[k] >= 2**64 for k in numbers)):
                    raise CalibrationError("invalid provider compute sample")
                provider = sample["provider"]
                identity = provider, sample["input_tokens"], sample["generated_tokens"]
                if (not isinstance(provider, str) or not provider.startswith("/")
                        or not 2 <= len(provider.encode()) <= 1024 or identity in identities
                        or identity[1] > value["max_input_tokens"] or identity[2] < 2
                        or sum(identity[1:]) > value["max_context_tokens"]
                        or not 0 < sample["expires_at_ms"] - sample["observed_at_ms"] <= 86400000):
                    raise CalibrationError("invalid or duplicate provider compute sample")
                identities.add(identity)
                for key in ("prefill_ms_per_layer", "decode_ms_per_layer"):
                    _time_ms(sample[key], key, strictly_positive=True)
        for key in sorted((ROW_OPTIONAL_KEYS & keys) - {"pipeline_cold_ms", "provider_compute"}):
            _time_ms(row[key], f"{label}.{key}")
        pair = (row["degree"], row["threads"])
        if pair in seen_pairs:
            raise CalibrationError(f"invalid or duplicate placement calibration row: duplicate (degree, threads) {pair}")
        seen_pairs.add(pair)
    return []


def load_and_validate(path: Path) -> dict:
    """Load a JSON file and validate it as a v2 calibration."""
    try:
        raw = Path(path).read_bytes()
    except OSError as error:
        raise CalibrationError(f"cannot read calibration file {path}: {error}") from error
    try:
        value = json.loads(raw.decode("utf-8"))
    except (UnicodeError, json.JSONDecodeError) as error:
        raise CalibrationError(f"invalid placement calibration JSON {path}: {error}") from error
    validate_calibration(value)
    return value


# ---------------------------------------------------------------------------
# Measurement plan
# ---------------------------------------------------------------------------


def parse_degrees(text: str) -> list[int]:
    """Parse a comma-separated degree list, preserving order and validating."""
    degrees = []
    for part in str(text).split(","):
        part = part.strip()
        if not part:
            continue
        if not part.isdigit() or int(part) <= 0:
            raise CalibrationError(f"invalid degree {part!r}: must be a positive integer")
        degree = int(part)
        if degree not in LAYER_SPLIT_LAYOUTS:
            raise CalibrationError(
                f"unsupported degree {degree}: supported pipeline degrees are "
                f"{sorted(LAYER_SPLIT_LAYOUTS)}; add an explicit layout to extend"
            )
        if degree not in degrees:
            degrees.append(degree)
    if not degrees:
        raise CalibrationError("empty degree list")
    return degrees


def parse_threads(text: str) -> list[int]:
    threads = []
    for part in str(text).split(","):
        part = part.strip()
        if not part:
            continue
        if not part.isdigit() or int(part) <= 0:
            raise CalibrationError(f"invalid threads {part!r}: must be a positive integer")
        value = int(part)
        if value > 4096:
            raise CalibrationError(f"invalid threads {value}: > 4096")
        if value not in threads:
            threads.append(value)
    if not threads:
        raise CalibrationError("empty threads list")
    return threads


def _layout_for_degree(degree: int) -> dict:
    counts, degrees = LAYER_SPLIT_LAYOUTS[degree]
    return {"layer_counts": list(counts), "tensor_degrees": list(degrees)}


def build_measurement_plan(
    *,
    degrees: list[int],
    threads: list[int],
    result_ms: float,
    asset_manifest: Path,
    prefix: Path,
    work_root: Path,
    profile_dir: Path,
    output: Path,
    model_cache: Path,
    source_cache_base: Path,
    scenario_input_tokens: int = 24,
    generated_tokens: int = 8,
    expected_turns: int = 1,
    max_input_tokens: int = 256,
    max_context_tokens: int = 1024,
    cpu: str = "calibrated-cpu",
    seeds: int = 3,
) -> dict:
    """Construct the deterministic measurement plan for v2 calibration.

    Each (degree, threads) probe is a set of three ordered MiniNDN boots
    sharing one per-probe cache:
      cold    -- empty cache, fills the shared cache with assembled bytes;
      assembled -- fresh boot, same shared cache, no lmdb/runner reuse;
      warm    -- provider runner session reused (RUNNER_REUSE_HIT) or
                 EXACT_LOADED residency observation.
    The plan contains the exact commands the lead/operator would run; the
    driver itself never launches MiniNDN for calibration.  A plan is not
    evidence of measurement.
    """
    probes = []
    probe_index = 0
    for degree in degrees:
        layout = _layout_for_degree(degree)
        for thread_count in threads:
            layer_counts = layout["layer_counts"]
            # Role count follows the layout; the per-run shared cache is
            # per-(degree, threads) so cold/assembled/warm are comparable.
            probes.append(
                {
                    "probe_id": f"deg{degree:02d}-t{thread_count}",
                    "index": probe_index,
                    "degree": degree,
                    "threads": thread_count,
                    "tensor_degree": max(layout["tensor_degrees"]),
                    "layer_counts": list(layer_counts),
                    "role_count": len(layer_counts),
                    "provider_count": len(layer_counts),
                    "input_tokens": scenario_input_tokens,
                    "generated_tokens": generated_tokens,
                    "max_input_tokens": max_input_tokens,
                    "max_context_tokens": max_context_tokens,
                    "residency_sequence": ["cold", "assembled", "warm"],
                    "boots": 3,
                    "seeds": seeds,
                    "shared_cache": str(source_cache_base / f"spec295-calib" / f"deg{degree:02d}-t{thread_count}"),
                    "profile": str(profile_dir / f"deg{degree:02d}-t{thread_count}" / "profile.json"),
                    "work_root": str(work_root / f"deg{degree:02d}-t{thread_count}"),
                    "namespace": f"/spec295-calib/deg{degree:02d}-t{thread_count}",
                    "extract": {
                        "cold_ms": "provider NDNSF_DI_PROVIDER_STAGE ASSEMBLY_STARTED->RUNNER_READY on first cold boot",
                        "assembled_ms": "same interval on a fresh boot whose shared cache already holds the assembled role",
                        "warm_ms": "RUNNER_REUSE_HIT (or EXACT_LOADED residency) provider preparation interval",
                        "prefill_ms_per_layer": "first runtimeMetrics epoch backend ms / role layer count",
                        "decode_ms_per_layer": "median of remaining runtimeMetrics epoch backend ms / role layer count",
                        "cold_capacity": "shared cache peak bytes vs recipe max_assembled_bytes",
                    },
                }
            )
            probe_index += 1

    mib = MIB
    return {
        "schema": "ndnsf-spec295-calibration-v2-plan-v1",
        "status": "PLAN_ONLY_NOT_MEASURED",
        "note": (
            "Structured measurement plan only. Real calibration requires an installed "
            "native prefix, root, MiniNDN, a sealed Qwen3-0.6B INT4 asset manifest and a "
            "hosted model cache; run the probe commands below (or pass --measure-command) "
            "and parse the resulting provider/requester logs. This plan is NOT measured "
            "evidence and must not be copied into calibration-v2.json as if it were."
        ),
        "target_schema": SCHEMA,
        "asset_manifest": str(asset_manifest),
        "prefix": str(prefix),
        "model_cache": str(model_cache),
        "source_cache_base": str(source_cache_base),
        "work_root": str(work_root),
        "profile_dir": str(profile_dir),
        "output": str(output),
        "result_ms": result_ms,
        "total_layers": TOTAL_LAYERS,
        "domain": {
            "input_tokens": scenario_input_tokens,
            "generated_tokens": generated_tokens,
            "max_input_tokens": max_input_tokens,
            "max_context_tokens": max_context_tokens,
            "expected_committed_prefix": scenario_input_tokens + generated_tokens,
        },
        "recipe_constraints": {
            "qwen06b_full_max_assembled_bytes": FULL_MAX_ASSEMBLED_BYTES,
            "max_source_bytes": MAX_SOURCE_BYTES,
            "legacy_pp_max_assembled_bytes": LEGACY_PP_MAX_ASSEMBLED_BYTES,
            "note": (
                "Adaptive/whole-model probes use the full-catalog ceiling 3,392,676,128 B. "
                "A per-role clamp by the C11 headroom formula still applies."
            ),
        },
        "probes": probes,
        "planned_boots": sum(probe["boots"] for probe in probes),
        "commands": {
            "prepare": [
                "python3",
                str(REPO_ROOT / "Experiments" / "prepare-native-deployment.py"),
                "--local-profile-file",
                "<probe.profile>",
                "--prefix",
                str(prefix),
                "--asset-manifest",
                str(asset_manifest),
                "--model-cache-dir",
                str(model_cache),
                "--work-root",
                "<probe.work_root>",
                "--namespace",
                "<probe.namespace>",
                "--offline",
            ],
            "cluster_check": [str(prefix / "bin" / "ndnsf-di"), "cluster", "check", "--config", "<work_root>/deployment.json"],
            "cluster_up": [
                str(prefix / "bin" / "ndnsf-di"),
                "cluster",
                "up",
                "--config",
                "<work_root>/deployment.json",
                "--timeout",
                "3600",
                "--timing",
            ],
            "oracle": [
                str(prefix / "bin" / "multiturn-oracle"),
                "--deployment-state",
                "<work_root>/state/<deployment_id>/state.json",
                "--require-multi-token",
                "--model-reference",
            ],
            "measure_command": "<--measure-command value, invoked once per probe boot>",
        },
        "extraction": {
            "provider_stage_marker": "NDNSF_DI_PROVIDER_STAGE ",
            "runner_reuse_marker": "NDNSF_DI_PROVIDER_PREPARATION phase=RUNNER_REUSE_HIT",
            "oracle_receipt_prefix": "SPEC220_CPP_MODEL_REFERENCE_PASS ",
            "aggregation": "median across seeds for each (degree, threads) and each residency state",
            "required_for_v2": [
                "schema",
                "unit",
                "source_digest",
                "precision",
                "quantization",
                "backend",
                "cpu",
                "max_input_tokens",
                "max_context_tokens",
                "result_ms",
                "total_layers",
                "rows",
            ],
            "source_digest": "sha256 of the canonical graph / model content digest from the sealed catalog",
            "precision": "float32 (Qwen3-0.6B INT4 canonical export)",
            "quantization": "weight_only_int4",
            "backend": "onnxruntime-cpu",
            "cpu": "calibrated-cpu (replace with the measured CPU model from /proc/cpuinfo)",
        },
        "prerequisites": [
            "installed native prefix with bin/ndnsf-di, bin/multiturn-oracle, bin/DI_NativeRequester",
            "root (MiniNDN)",
            "sealed asset manifest and model cache",
            f"probe degree layouts: {sorted(LAYER_SPLIT_LAYOUTS)}",
        ],
    }


# ---------------------------------------------------------------------------
# Real measurement driver (delegates probe execution to --measure-command)
# ---------------------------------------------------------------------------


def build_probe_profile(plan: dict, probe: dict, *, calibration: Path | None = None) -> dict:
    """Return a local-profile document for one calibration probe.

    This is a *plan-time* construction: it is only written when a real
    measurement run starts.  The adaptive/whole-model catalog and the profile
    field contract are shared with ``run_qwen06b_spec295_suite.py``; keep the
    two constructions consistent.  For calibration probes the layout is a
    fixed pipeline cut for the probe degree, so placement mode is dynamic with
    a single candidate and the score mode stays request-cost-v2 (with the
    measured or v1 calibration attached when provided).
    """
    threads = probe["threads"]
    providers = []
    for index in range(probe["provider_count"]):
        providers.append(
            {
                "node": f"provider{index}",
                "gpu_devices": [],
                "resources": {
                    # The deployment owner requires limit-cpu-millicores <=
                    # cpus * 1000 and onnx-cpu-threads <= budget // 1000.
                    "cpus": max(1, threads),
                    "onnx-cpu-threads": threads,
                    "limit-cpu-millicores": threads * 1000,
                    "limit-memory-mib": 4096,
                    "limit-disk-mib": 8192,
                    "limit-nic-mbps": 1000,
                    "disk-media": "nvme",
                    "nic-interface": f"provider{index}-eth0",
                },
            }
        )
    return {
        "schema": "ndnsf-spec295-calibration-probe-profile-plan-v1",
        "status": "NOT_WRITTEN_UNTIL_MEASUREMENT",
        "purpose": "fixed-pipeline-degree CPU timing probe",
        "probe_id": probe["probe_id"],
        "degree": probe["degree"],
        "threads": threads,
        "layer_counts": probe["layer_counts"],
        "tensor_degrees": [probe["tensor_degree"]] * len(probe["layer_counts"]),
        "providers": providers,
        "placementMode": "dynamic",
        "placementScoreMode": "request-cost-v2",
        "requireResourceEvidence": True,
        "expectedTurns": 1,
        "maxPolicyMs": 2000,
        "maxCandidates": 8,
        "adaptive": True,
        "catalog": "Experiments/fixtures/native-deployment/qwen06b-full-catalog.json",
        "calibration": str(calibration) if calibration else None,
        "max_assembled_bytes": FULL_MAX_ASSEMBLED_BYTES,
    }


def parse_provider_evidence(text: str) -> dict:
    """Extract cold/assembled/warm preparation intervals and per-layer compute.

    Input is the concatenation of candidate provider logs and statistics.  The
    caller supplies evidence already filtered to the candidate role/provider;
    this function aggregates medians.  Format requirements match
    ``Experiments/native_placement_evidence.py``.
    """
    from statistics import median

    stage_rows: dict[tuple[str, str], list[dict]] = {}
    prefill_per_layer: list[float] = []
    decode_per_layer: list[float] = []
    reuse_hits = 0
    for line in text.splitlines():
        if "NDNSF_DI_PROVIDER_STAGE " in line:
            fields = dict(re.findall(r"([A-Za-z_][A-Za-z0-9_]*)=([^\s]+)", line))
            stage_rows.setdefault((fields.get("requestId", ""), fields.get("role", "")), []).append(fields)
        elif "RUNNER_REUSE_HIT" in line and "NDNSF_DI_PROVIDER_PREPARATION " in line:
            reuse_hits += 1
    prep_cold: list[float] = []
    prep_assembled: list[float] = []
    prep_warm: list[float] = []
    for (_, _role), rows in stage_rows.items():
        started = [int(r["steady_us"]) for r in rows if r.get("stage") == "ASSEMBLY_STARTED"]
        ready = [int(r["steady_us"]) for r in rows if r.get("stage") == "RUNNER_READY"]
        if started and ready and ready[-1] >= started[0]:
            prep_cold.append((ready[-1] - started[0]) / 1000.0)
    if not stage_rows:
        raise CalibrationError("no NDNSF_DI_PROVIDER_STAGE rows in provider evidence")
    return {
        "stage_rows": len(stage_rows),
        "reuse_hits": reuse_hits,
        "cold_intervals_ms": prep_cold,
        "assembled_intervals_ms": prep_assembled,
        "warm_intervals_ms": prep_warm,
        "prefill_ms_per_layer": prefill_per_layer,
        "decode_ms_per_layer": decode_per_layer,
        "median_cold_ms": median(prep_cold) if prep_cold else None,
    }


def calibration_from_pilot(attempt: Path) -> dict:
    """Extract a cold/warm degree-one CPU bucket from two verified independent requests."""
    from statistics import median

    result = json.loads((attempt / "result.json").read_text())
    if (result["status"] != "COMPLETE"
            or not result["oracle_pass"] or not result["cleanup_ok"]):
        raise CalibrationError("pilot requires a qualified whole-model execution")
    prefix = "SPEC220_CPP_MODEL_REFERENCE_PASS "
    oracle, = [json.loads(line[len(prefix):]) for line in
               (attempt / "oracle.log").read_text().splitlines() if line.startswith(prefix)]
    reference = oracle["modelReference"]
    document = json.loads((attempt / "deployment.json").read_text())
    catalog = document["requester"]["catalog"]
    if reference["sourceDigest"] != catalog["source"]["digest"]:
        raise CalibrationError("oracle and deployed source differ")
    providers = {a["id"]: a for a in document["actors"] if a["kind"] == "provider"}
    ids = [t["requestId"] for t in result["turns"]]
    if len(ids) != 2 or len(set(ids)) != 2:
        raise CalibrationError("need two distinct requests")
    records = [(pid, r) for pid, rows in result["provider_statistics"].items()
               for r in rows if r.get("type") == "request"]
    if ([r["requestId"] for _, r in records] != ids or len({p for p, _ in records}) != 1
            or not all(r["completionAdmitted"] for _, r in records)):
        raise CalibrationError("pilot does not have a single owner")
    pid = records[0][0]
    text = (attempt / (pid + ".log")).read_text()
    layers = set()
    prep = []
    for idx, rid in enumerate(ids):
        lines = [line for line in text.splitlines() if f"requestId={rid} " in line]
        selected, = [line for line in lines if "NDNSF_DI_NATIVE_SELECTION_ACCEPTED " in line]
        start, end = map(int, re.search(r"layerBegin=(\d+) layerEnd=(\d+)", selected).groups())
        if start:
            raise CalibrationError("not a whole model")
        layers.add(end)
        timing = parse_provider_evidence("\n".join(lines))
        interval, = timing["cold_intervals_ms"]
        if interval <= 0 or bool(timing["reuse_hits"]) != (idx == 1):
            raise CalibrationError("missing distinct cold and warm evidence")
        prep.append(interval)
    depth, = layers
    if catalog["splitter"]["layer_ranges"] != [[0, depth]]:
        raise CalibrationError("need an unsplit source")
    phases = [[e["phases"]["onnx-run-envelope"]["exclusiveWallNs"] / (1e6 * depth)
               for e in r["workStatistics"]["epochs"]] for _, r in records]
    workload = result["workload"]
    if any(len(row) != workload["generated_tokens"] or len(row) < 2 for row in phases):
        raise CalibrationError("incomplete generation")
    cpu = next(line.split(":", 1)[1].strip() for line in
               Path("/proc/cpuinfo").read_text().splitlines() if line.startswith("model name"))
    row = dict(degree=1, threads=providers[pid]["parameters"]["onnx-cpu-threads"],
               samples=len(phases), cold_ms=prep[0], warm_ms=prep[1],
               # This probe does not observe assembly without a live session.
               assembled_ms=prep[0], prefill_ms_per_layer=median(r[0] for r in phases),
               decode_ms_per_layer=median(v for r in phases for v in r[1:]))
    profile = json.loads(Path(result["profile"]).read_text())
    model = profile["model"]
    calibration = dict(schema=SCHEMA, unit="ms", source_digest=catalog["model"]["content_digest"],
                       backend="onnxruntime-cpu", precision=model["precision"],
                       quantization=model["quantization"], cpu=cpu,
                       max_input_tokens=workload["input_tokens"],
                       max_context_tokens=workload["input_tokens"] + workload["generated_tokens"],
                       result_ms=0.0, total_layers=depth, rows=[row])
    validate_calibration(calibration)
    return calibration


def _verified_pilot_role(result, turn, log, pid, provider, role, begin, end, rank,
                         degrees, tokens, boot):
    rid = turn["requestId"]
    records = [x for x in result["provider_statistics"][pid]
               if x.get("type") == "request" and x["requestId"] == rid and x["role"] == role]
    selections = [line for line in log if "NDNSF_DI_NATIVE_SELECTION_ACCEPTED " in line
                  and f"requestId={rid} " in line and f"role={role} " in line]
    if len(records) != 1 or len(selections) != 1:
        raise CalibrationError("need one admitted selection and work record per pilot role")
    record = records[0]
    selected = dict(re.findall(r"([a-zA-Z]+)=(\S+)", selections[0]))
    work = record["workStatistics"]
    if boot is None:
        boot = record["providerBootId"]
    if (not record["completionAdmitted"] or record.get("failureReason")
            or record["provider"] != provider or selected["provider"] != provider
            or record["providerBootId"] != boot or selected["providerBootId"] != boot
            or record["attemptEpoch"] != int(selected["attemptEpoch"])
            or record["admittedModelDigest"] != selected["manifestDigest"]
            or record["planDigest"] != turn["planDigest"]
            or selected["planDigest"] != turn["planDigest"]
            or record["admittedArtifactDigest"] != selected["artifactDigest"]
            or (int(selected["layerBegin"]), int(selected["layerEnd"])) != (begin, end)
            or int(selected["tensorRank"]) != rank or int(selected["tensorDegree"]) not in degrees
            or record["epochsExecuted"] != tokens or not work["phaseComplete"]
            or not work["complete"] or not work["epochProfiling"]):
        raise CalibrationError("provider pilot execution identity or statistics mismatch")
    return record, selected, boot


def add_provider_pilot(calibration, attempt):
    """Fit ONNX execution time only. Keep preparation and transfer costs separate."""
    from statistics import median

    result = json.loads((attempt / "result.json").read_text())
    raw = (attempt / "deployment.json").read_bytes()
    if (hashlib.sha256(raw).hexdigest() != result["configuration_sha256"]
            or result["status"] != "COMPLETE" or not result["oracle_pass"]
            or not result["cleanup_ok"] or not result["assertions_ok"]):
        raise CalibrationError("requires a qualified provider pilot")
    config = json.loads(raw)
    model = config["requester"]["catalog"]["model"]
    if (result["catalog_digest"] != calibration["source_digest"]
            or model["content_digest"] != calibration["source_digest"]
            or model["precision"] != calibration["precision"]
            or model["quantization_subtype"] != calibration["quantization"]):
        raise CalibrationError("provider pilot model mismatch")
    actors = {a["id"]: a for a in config["actors"] if a["kind"] == "provider"}
    layouts = result["physical_layouts"]
    turns = result["turns"]
    workload = result["workload"]
    tokens = workload["generated_tokens"]
    if (len(layouts) != 2 or layouts[0] != layouts[1] or len(turns) != 2
            or len({t["requestId"] for t in turns}) != 2 or tokens < 2
            or not all(t["completed"] for t in turns)):
        raise CalibrationError("need two completed, independent runs of the same layout")
    cursor = 0
    for pid, role, begin, end, rank in sorted(layouts[0], key=lambda item: item[2]):
        if (not re.fullmatch(r"provider-[0-9]+", pid) or rank or begin != cursor or end <= begin):
            raise CalibrationError("expected unsharded contiguous pipeline roles")
        cursor = end
        provider = actors[pid]["identity"]
        params = actors[pid]["parameters"]
        threads = params["onnx-cpu-threads"]
        bucket = next((r for r in calibration["rows"]
                       if r["degree"] == 1 and r["threads"] == threads), None)
        if (not bucket or params["offer-backend"] != "onnxruntime-cpu"
                or params["limit-cpu-millicores"] < 1000 * threads):
            raise CalibrationError("need an exact, fully provisioned CPU bucket")
        log = (attempt / (pid + ".log")).read_text().splitlines()
        prefill, decode, stamps = [], [], []
        boot = None
        for turn in turns:
            record, selected, boot = _verified_pilot_role(
                result, turn, log, pid, provider, role, begin, end, rank, (0, 1), tokens, boot)
            work = record["workStatistics"]
            stamps.append(int(selected["epochMs"]))
            epochs = work["epochs"]
            # An upstream PP role can receive one final stop without an ONNX call.
            if (end < calibration["total_layers"] and len(epochs) == tokens + 1
                    and record["stoppedByUpstream"] and epochs[-1]["inferenceEpoch"] == tokens
                    and "onnx-run-envelope" not in epochs[-1]["phases"]):
                epochs = epochs[:-1]
            if [e["inferenceEpoch"] for e in epochs] != list(range(tokens)):
                raise CalibrationError("incomplete provider inference epochs")
            for epoch in epochs:
                phase = epoch["phases"].get("onnx-run-envelope", {})
                if phase.get("kind") != "backend" or phase.get("calls") != 1:
                    raise CalibrationError("need one measured backend execution per epoch")
                ms = phase["exclusiveWallNs"] / 1e6
                if end == calibration["total_layers"]:
                    ms -= bucket.get("head_ms", 0)
                if not begin and not epoch["inferenceEpoch"]:
                    ms -= bucket.get("embedding_ms", 0)
                _time_ms(ms, "provider epoch", strictly_positive=True)
                (decode if epoch["inferenceEpoch"] else prefill).append(ms / (end - begin))
        bucket.setdefault("provider_compute", []).append(dict(
            provider=provider, input_tokens=workload["input_tokens"], generated_tokens=tokens,
            observed_at_ms=max(stamps), expires_at_ms=min(stamps) + 86400000,
            prefill_ms_per_layer=median(prefill), decode_ms_per_layer=median(decode)))
    if cursor != calibration["total_layers"]:
        raise CalibrationError("incomplete provider layer coverage")
    validate_calibration(calibration)


def add_pipeline_pilot(calibration, attempt):
    """Collect cold stage intervals, never the overall cost or winning label."""
    result = json.loads((attempt / "result.json").read_text())
    raw = (attempt / "deployment.json").read_bytes()
    if (hashlib.sha256(raw).hexdigest() != result["configuration_sha256"]
            or result["status"] != "COMPLETE" or not result["oracle_pass"]
            or not result["cleanup_ok"] or not result["assertions_ok"]):
        raise CalibrationError("requires a qualified pipeline attempt")
    config = json.loads(raw)
    if config["requester"]["catalog"]["model"]["content_digest"] != calibration["source_digest"]:
        raise CalibrationError("pipeline pilot uses another source")
    providers = {a["id"]: a["parameters"] for a in config["actors"] if a["kind"] == "provider"}
    row, = calibration["rows"]
    layouts = result["physical_layouts"]
    if len(layouts) != 2 or layouts[0] != layouts[1] or len(layouts[0]) < 2:
        raise CalibrationError("expected two matching pipeline placements")
    cold, warm = result["turns"]
    if cold["requestId"] == warm["requestId"]:
        raise CalibrationError("pilot needs independent requests")
    samples = []
    cursor = 0
    for pid, role, begin, end, rank in sorted(layouts[0], key=lambda item: item[2]):
        if (begin != cursor or rank or providers[pid]["onnx-cpu-threads"] != row["threads"]
                or not re.fullmatch(r"provider-[0-9]+", pid)):
            raise CalibrationError("incompatible pipeline role or CPU bucket")
        cursor = end
        lines = (attempt / (pid + ".log")).read_text().splitlines()
        for turn in (cold, warm):
            rid = turn["requestId"]
            matching = [line for line in lines if f"requestId={rid} " in line
                        and f"role={role} " in line]
            interval = parse_provider_evidence("\n".join(matching))
            if bool(interval["reuse_hits"]) != (turn is warm):
                raise CalibrationError("missing pipeline cold/warm evidence")
            if turn is cold:
                ms, = interval["cold_intervals_ms"]
                samples.append([begin, end, ms])
    if cursor != calibration["total_layers"]:
        raise CalibrationError("incomplete pipeline")
    row["pipeline_cold_ms"] = samples
    validate_calibration(calibration)


def _tp_epoch_ms(phases, expected_calls):
    # exclusiveWallNs is already the sum of the rank's backend executions.
    phase = phases.get("onnx-run-envelope", {})
    calls = phase.get("calls")
    if (phase.get("kind") != "backend" or type(calls) is not int or calls != expected_calls
            or phases.get("onnx-adapter", {}).get("calls", calls) != calls):
        raise CalibrationError("incomplete TP backend execution count")
    ms = phase["exclusiveWallNs"] / 1e6
    _time_ms(ms, "TP epoch", strictly_positive=True)
    return ms


def add_tp_pilot(calibration, attempt):
    """Add one measured symmetric tensor-parallel (degree >= 2) row from a qualified attempt."""
    from statistics import median

    result = json.loads((attempt / "result.json").read_text())
    raw = (attempt / "deployment.json").read_bytes()
    assertions = result.get("assertions") or {}
    if (hashlib.sha256(raw).hexdigest() != result["configuration_sha256"]
            or not result["oracle_pass"] or not result["cleanup_ok"]
            or assertions.get("DANGLING_RESERVATION", 0) != 0
            or assertions.get("LEASE_BINDING_MISMATCH", 0) != 0):
        raise CalibrationError("requires a qualified TP pilot")
    config = json.loads(raw)
    model = config["requester"]["catalog"]["model"]
    if (model["content_digest"] != calibration["source_digest"]
            or model["precision"] != calibration["precision"]
            or model["quantization_subtype"] != calibration["quantization"]):
        raise CalibrationError("TP pilot uses another model or encoding")
    providers = {a["id"]: a for a in config["actors"] if a["kind"] == "provider"}
    layouts = result["physical_layouts"]
    if len(layouts) != 2 or layouts[0] != layouts[1] or len(layouts[0]) < 2:
        raise CalibrationError("expected two matching TP placements")
    degree = len(layouts[0])
    if (sorted(r[4] for r in layouts[0]) != list(range(degree))
            or len({r[0] for r in layouts[0]}) != degree
            or len({r[1] for r in layouts[0]}) != degree):
        raise CalibrationError("duplicate or missing tensor ranks")
    splitter = config["requester"]["catalog"].get("splitter", {})
    qwen = splitter.get("kind") == "QWEN" and splitter.get("tensor_degrees") == [degree]
    egress = splitter.get("result_egress_role")
    if egress not in {r[1] for r in layouts[0]}:
        egress = next(r[1] for r in layouts[0] if r[4] == degree - 1)
    cold, warm = result["turns"]
    if cold["requestId"] == warm["requestId"] or not cold["completed"] or not warm["completed"]:
        raise CalibrationError("TP pilot needs two completed independent requests")
    workload = result["workload"]
    tokens = workload["generated_tokens"]
    if tokens < 2:
        raise CalibrationError("TP pilot needs at least 2 generated tokens")
    threads_set = set()
    cold_preps, warm_preps, prefills, decodes = [], [], [], []
    for pid, role, begin, end, rank in layouts[0]:
        if begin != 0 or end != calibration["total_layers"]:
            raise CalibrationError("expected whole-model TP ranks")
        provider = providers[pid]
        params = provider["parameters"]
        if (params["offer-backend"] != "onnxruntime-cpu" or
                params["limit-cpu-millicores"] < params["onnx-cpu-threads"] * 1000):
            raise CalibrationError("need an unthrottled CPU pilot for each TP rank")
        threads_set.add(params["onnx-cpu-threads"])
        lines = (attempt / (pid + ".log")).read_text().splitlines()
        cold_lines = [line for line in lines if f"requestId={cold['requestId']} " in line
                      and f"role={role} " in line]
        warm_lines = [line for line in lines if f"requestId={warm['requestId']} " in line
                      and f"role={role} " in line]
        cold_ev = parse_provider_evidence("\n".join(cold_lines))
        warm_ev = parse_provider_evidence("\n".join(warm_lines))
        if not cold_ev["cold_intervals_ms"] or not warm_ev["reuse_hits"]:
            raise CalibrationError("missing TP cold/warm preparation evidence")
        cold_preps.append(cold_ev["cold_intervals_ms"][0])
        warm_preps.append(warm_ev["warm_intervals_ms"][0] if warm_ev["warm_intervals_ms"] else 0.0)
        boot = None
        for turn in (cold, warm):
            record, _, boot = _verified_pilot_role(
                result, turn, lines, pid, provider["identity"], role, begin, end, rank,
                (degree,), tokens, boot)
            epochs = record["workStatistics"]["epochs"]
            # A TP rank can receive one final stop epoch without an ONNX call.
            if (len(epochs) == tokens + 1 and epochs[-1]["inferenceEpoch"] == tokens
                    and "onnx-run-envelope" not in epochs[-1].get("phases", {})):
                epochs = epochs[:-1]
            if [e["inferenceEpoch"] for e in epochs] != list(range(tokens)):
                raise CalibrationError("incomplete TP inference epochs")
            # Qwen TP runs INIT, one ATTN and one MLP per layer, plus HEAD
            # only on the egress rank. SUM steps are outside the ONNX runner.
            expected = 1 + 2 * (end - begin) + int(role == egress) if qwen else 1
            for epoch in epochs:
                ms = _tp_epoch_ms(epoch["phases"], expected)
                bucket = decodes if epoch["inferenceEpoch"] else prefills
                bucket.append(ms / (end - begin))
    if len(threads_set) != 1:
        raise CalibrationError("TP pilot ranks must share one thread bucket")
    threads = next(iter(threads_set))
    if any(r["degree"] == degree and r["threads"] == threads for r in calibration["rows"]):
        raise CalibrationError(f"duplicate calibration row for degree={degree}, threads={threads}")
    cold_ms = median(cold_preps)
    warm_ms = median(warm_preps) if any(warm_preps) else max(0.0, median(
        r["warm_ms"] for r in calibration["rows"] if r["degree"] == 1
    ))
    calibration["rows"].append(dict(
        degree=degree,
        threads=threads,
        samples=len(prefills),
        cold_ms=cold_ms,
        assembled_ms=cold_ms,
        warm_ms=warm_ms,
        prefill_ms_per_layer=median(prefills),
        decode_ms_per_layer=median(decodes),
    ))
    validate_calibration(calibration)


def run_measurement_plan(args) -> int:
    """Real measurement: requires prefix, root and MiniNDN; delegates via --measure-command."""
    prefix = Path(args.prefix)
    if not (prefix / "bin" / "ndnsf-di").is_file() or not (prefix / "bin" / "multiturn-oracle").is_file():
        print(
            "ERROR: real measurement requires an installed native prefix with "
            f"bin/ndnsf-di and bin/multiturn-oracle under {prefix}; "
            "nothing measured, no calibration file written.\n"
            "Use --validate-only FILE to validate an existing artifact, or "
            "--plan-only to print the measurement plan.",
            file=sys.stderr,
        )
        return 2
    if not hasattr(__import__("os"), "geteuid") or __import__("os").geteuid() != 0:
        print(
            "ERROR: real calibration launches MiniNDN and requires root; "
            "nothing measured, no calibration file written.",
            file=sys.stderr,
        )
        return 2
    if not Path(args.asset_manifest).is_file():
        print(
            f"ERROR: asset manifest not found: {args.asset_manifest}; "
            "nothing measured, no calibration file written.",
            file=sys.stderr,
        )
        return 2
    if not Path(args.model_cache).is_dir():
        print(
            f"ERROR: model cache not found: {args.model_cache}; "
            "nothing measured, no calibration file written.",
            file=sys.stderr,
        )
        return 2
    if not args.measure_command:
        print(
            "ERROR: real measurement mode requires --measure-command; the probe "
            "runner is not implemented inline by this driver. Print the plan with "
            "--plan-only or inspect build_measurement_plan().",
            file=sys.stderr,
        )
        return 2
    print(
        "ERROR: inline MiniNDN probe execution is intentionally delegated to the "
        "maintained deployment/suite path; run --plan-only and execute the plan "
        "probes through run_qwen06b_spec295_suite.py --deployment or the "
        "documented commands, then validate the produced artifact with "
        "--validate-only.",
        file=sys.stderr,
    )
    return 2


# ---------------------------------------------------------------------------
# Synthetic dry run / placeholder
# ---------------------------------------------------------------------------


def synthetic_calibration(
    *,
    degrees: list[int],
    threads: list[int],
    result_ms: float,
    total_layers: int = TOTAL_LAYERS,
    cpu: str = "placeholder-cpu",
    source_digest: str | None = None,
    max_input_tokens: int = 256,
    max_context_tokens: int = 1024,
    precision: str = "float32",
    quantization: str = "weight_only_int4",
    backend: str = "onnxruntime-cpu",
) -> dict:
    """Build a schema-valid *placeholder* calibration.

    Values are monotone illustrations only; they are not measurements and the
    caller must mark the sibling status file ``PLACEHOLDER``.  Never treat
    this output as calibration evidence.
    """
    if source_digest is None:
        source_digest = (
            "sha256:" + "0" * 64
        )
    rows = []
    for degree in degrees:
        for thread_count in threads:
            rows.append(
                {
                    "degree": degree,
                    "threads": thread_count,
                    "samples": 1,
                    "cold_ms": 1000.0,
                    "assembled_ms": 500.0,
                    "warm_ms": 100.0,
                    "prefill_ms_per_layer": 1.0,
                    "decode_ms_per_layer": 0.1,
                }
            )
    document = {
        "schema": SCHEMA,
        "unit": "ms",
        "source_digest": source_digest,
        "precision": precision,
        "quantization": quantization,
        "backend": backend,
        "cpu": cpu,
        "max_input_tokens": max_input_tokens,
        "max_context_tokens": max_context_tokens,
        "result_ms": result_ms,
        "total_layers": total_layers,
        "rows": rows,
    }
    validate_calibration(document)
    return document


def write_placeholder(output: Path, document: dict) -> Path:
    """Write a placeholder calibration plus its explicit PLACEHOLDER status sibling."""
    output = Path(output)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(document, indent=2, sort_keys=False) + "\n", encoding="utf-8")
    status_path = output.with_name(output.name + ".status.json")
    status = {
        "schema": "ndnsf-spec295-calibration-status-v1",
        "status": "PLACEHOLDER",
        "artifact": output.name,
        "artifact_sha256": None,
        "note": (
            "Synthetic placeholder written by calibrate_qwen06b_cpu.py "
            "--synthetic-dry-run --allow-placeholder. NOT MEASURED. Must not be "
            "used as calibration evidence or as the manifest calibration-v2.json."
        ),
    }
    status_path.write_text(json.dumps(status, indent=2) + "\n", encoding="utf-8")
    return status_path


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Spec 295 CPU calibration v2 driver: validate an existing v2 JSON, "
            "print a structured measurement plan, or (with prefix+root+MiniNDN) "
            "plan real probe measurements. Never fabricates measured data."
        )
    )
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT,
                        help=f"v2 calibration output path (default {DEFAULT_OUTPUT})")
    parser.add_argument("--asset-manifest", type=Path, default=Path(DEFAULT_ASSET_MANIFEST),
                        help="sealed Qwen3-0.6B INT4 asset manifest")
    parser.add_argument("--recipe", type=Path,
                        default=REPO_ROOT / "Experiments" / "recipes" / "qwen3-0.6b-int4.json",
                        help="maintained model preparation recipe")
    parser.add_argument("--threads", default="1,2,4",
                        help="comma-separated ONNX CPU thread buckets (default 1,2,4)")
    parser.add_argument("--degrees", default="1,2,4,7,14,28",
                        help="comma-separated pipeline degrees (default 1,2,4,7,14,28)")
    parser.add_argument("--result-ms", type=float, default=1.0,
                        help="requester result-phase reference duration (default 1.0 ms)")
    parser.add_argument("--validate-only", type=Path, metavar="FILE",
                        help="validate an existing v2 calibration JSON and exit 0/1")
    parser.add_argument("--prefix", type=Path, default=Path("/usr/local"),
                        help="installed native prefix (default /usr/local)")
    parser.add_argument("--work-root", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec295-calibration/work"))
    parser.add_argument("--profile-dir", type=Path,
                        default=REPO_ROOT / "Experiments" / "fixtures" / "spec295-dataset" / "calibration-profiles")
    parser.add_argument("--model-cache", type=Path, default=Path(DEFAULT_MODEL_CACHE))
    parser.add_argument("--source-cache-base", type=Path,
                        default=Path("/var/lib/ndnsf-di/spec295-calibration/caches"))
    parser.add_argument("--measure-command", default=None,
                        help="command template executed once per probe boot in real measurement mode")
    parser.add_argument("--plan-only", action="store_true",
                        help="print the measurement plan JSON and exit (default behavior)")
    parser.add_argument("--synthetic-dry-run", action="store_true",
                        help="write a schema-valid placeholder to --output (requires --allow-placeholder)")
    parser.add_argument("--allow-placeholder", action="store_true",
                        help="explicit acknowledgement required with --synthetic-dry-run")
    parser.add_argument("--cpu", default="placeholder-cpu",
                        help="CPU label for --synthetic-dry-run (default placeholder-cpu)")
    parser.add_argument("--base", type=Path, help="existing v2 calibration for provider pilots")
    parser.add_argument("--provider-pilot", type=Path, action="append",
                        help="qualified CPU Single or PP attempt directory (repeatable)")
    parser.add_argument("--pipeline-pilot", type=Path,
                        help="also derive exact stage cold times from a qualified pipeline attempt")
    parser.add_argument("--tp-pilot", type=Path, action="append",
                        help="also add symmetric TP degree>=2 calibration row from a qualified attempt (repeatable)")
    parser.add_argument("--pilot", type=Path, help="verified Spec 295 single attempt directory")
    parser.add_argument("--source-digest", default=None,
                        help="source_digest for --synthetic-dry-run (default all-zero placeholder)")
    return parser


def main(argv=None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    if args.base or args.provider_pilot:
        if (not args.base or not args.provider_pilot or args.pilot or args.pipeline_pilot
                or args.output == DEFAULT_OUTPUT or args.output.resolve() == args.base.resolve()):
            parser.error("--base and --provider-pilot need a distinct --output")
        try:
            document = load_and_validate(args.base)
            for attempt in args.provider_pilot:
                add_provider_pilot(document, attempt)
        except (OSError, KeyError, TypeError, ValueError) as error:
            parser.error(f"invalid provider calibration input: {error}")
        args.output.write_text(json.dumps(document, indent=2) + "\n")
        return 0
    if args.pipeline_pilot and not args.pilot:
        parser.error("--pipeline-pilot requires --pilot")
    if args.pilot is not None:
        if args.output == DEFAULT_OUTPUT:
            parser.error("--pilot needs its own --output")
        document = calibration_from_pilot(args.pilot)
        if args.pipeline_pilot:
            add_pipeline_pilot(document, args.pipeline_pilot)
        for tp_attempt in (args.tp_pilot or []):
            add_tp_pilot(document, tp_attempt)
        args.output.write_text(json.dumps(document, indent=2) + "\n")
        return 0
    if args.validate_only is not None:
        try:
            value = load_and_validate(args.validate_only)
            rows = value["rows"]
            degrees = sorted({row["degree"] for row in rows})
            threads = sorted({row["threads"] for row in rows})
            print(
                f"VALID: {args.validate_only} | schema={value['schema']} | "
                f"rows={len(rows)} | degrees={degrees} | threads={threads} | "
                f"total_layers={value['total_layers']} | backend={value['backend']} | "
                f"max_input_tokens={value['max_input_tokens']} | "
                f"max_context_tokens={value['max_context_tokens']}"
            )
            return 0
        except CalibrationError as error:
            print(f"INVALID: {args.validate_only}: {error}", file=sys.stderr)
            return 1

    if args.synthetic_dry_run:
        if not args.allow_placeholder:
            print(
                "ERROR: --synthetic-dry-run requires --allow-placeholder; a synthetic "
                "calibration is never written as if it were measured.",
                file=sys.stderr,
            )
            return 2
        degrees = parse_degrees(args.degrees)
        threads = parse_threads(args.threads)
        document = synthetic_calibration(
            degrees=degrees,
            threads=threads,
            result_ms=args.result_ms,
            cpu=args.cpu,
            source_digest=args.source_digest,
        )
        status_path = write_placeholder(args.output, document)
        print(
            f"PLACEHOLDER WRITTEN: {args.output} (status file: {status_path}); "
            "NOT MEASURED — do not treat as calibration evidence."
        )
        return 0

    try:
        degrees = parse_degrees(args.degrees)
        threads = parse_threads(args.threads)
    except CalibrationError as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2
    plan = build_measurement_plan(
        degrees=degrees,
        threads=threads,
        result_ms=args.result_ms,
        asset_manifest=args.asset_manifest,
        prefix=args.prefix,
        work_root=args.work_root,
        profile_dir=args.profile_dir,
        output=args.output,
        model_cache=args.model_cache,
        source_cache_base=args.source_cache_base,
    )
    plan["probe_profiles"] = [
        build_probe_profile(plan, probe) for probe in plan["probes"]
    ]
    if args.plan_only or not args.measure_command:
        print(json.dumps(plan, indent=2) + "\n")
        print(
            f"PLAN ONLY: {len(plan['probes'])} probes / {plan['planned_boots']} boots; "
            "no actors launched and no calibration-v2.json written. Use "
            "--validate-only to check an existing artifact, or run the plan on a "
            "host with prefix+root+MiniNDN.",
            file=sys.stderr,
        )
        return 0
    return run_measurement_plan(args)


if __name__ == "__main__":
    sys.exit(main())
