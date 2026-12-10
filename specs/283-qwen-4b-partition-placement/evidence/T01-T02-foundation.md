# Spec 283 T01/T02 foundation progress

## T01 asset/reference contract

- `Experiments/run-spec283-qwen-4b-partitions.py` validates a SEALED asset with
  the maintained `model_assets.validate_manifest` and records the manifest,
  recipe, model contract and per-role file digests.
- The plan phase freezes 71 layouts and 18 network conditions.
- Toy tests reject a corrupted sealed file, wrong output length, wrong prompt
  length and wrong state-vector length.
- A real frozen Qwen3-4B independent reference is not yet generated; this remains
  an open T01 item.

## T02 code progress

- optional `tensor_equal_alignment` catalog strategy: strict whole-head split is
  still the default; enabled TP-3 equal weights allocate 8 KV heads as 3/3/2.
- native test `ThreeRankEqualAlignmentUsesLargestRemainder` passes.
- local profiles accept up to four pipeline stages and expand a single
  tensor-parallel stage into rank roles; `--tensor-rank-weights` accepts a
  variable number of ranks.
- local directory mode with `--model-cache-dir` omits the legacy `repo` actor.

## Verification

```text
pytest tests/python/test_native_deployment_preparation.py \
       tests/python/test_spec283_qwen_4b_plan.py
48 passed

tp-tests --run_test=TensorParallel/PlanAndPlacement/ThreeRankEqualAlignmentUsesLargestRemainder
No errors detected
```

A generated TP-3 local profile with three Providers on one GPU and a shared
source cache completed `prepare-native-deployment.py` and
`ndnsf-di cluster check` with `CONFIGURATION_CHECKED`; the deployment has no
`repo` actor.

## First runtime failure boundary

A host smoke run of that TP-3 deployment stops at Provider start with a prefix
library mismatch:

```text
symbol lookup error:
.../libndnsf-distributed-inference.so: undefined symbol:
...computeNamingDigestBytes...
```

This is an installation-prefix artifact mismatch, not a split-plan assertion.
A clean consistent install prefix or a promoted release is required before the
3-Provider run can be counted as T02 evidence.
