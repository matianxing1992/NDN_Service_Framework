# Spec 283 handoff: Qwen3-4B INT4 partition and placement

## Where this work lives

- Repository: `NDN_Service_Framework`
- Branch: `spec283` (created from `Experimental@136de4443`)
- Latest code checkpoint: `1e5ec45f5` plus this handoff commit
- Active feature: `.specify/feature.json` points to
  `specs/283-qwen-4b-partition-placement`
- Note: the repository ignores `specs/`; these four handoff files were added with
  `git add -f`. A later edit in this directory also needs `git add -f`.

Read in this order:

1. `spec.md` — scenarios S1–S3, FR-01–FR-06, SC-01–SC-04
2. `plan.md` — exact TP/PP candidates, network matrix, code-path audit
3. `tasks.md` — T01–T04 and batch boundaries
4. `evidence/` — all measured results and first failure boundaries
5. `fixtures/` — ready-to-use local profiles for TP-3, PP-3, PP-4, TP-4

## Target machine

The handoff target has **two RTX 2080 Ti 22 GB** GPUs. Use them as:

- **Same-card group:** both Providers on GPU 0 for comparison with the local
  11 GB results (`providerDevices` all `["0"]`, `allowSharing=true`).
- **Exclusive-card group:** one Provider per GPU where `K <= 2`
  (`providerDevices=["0"]`, `["1"]`), for clean resource numbers.
- For K=3/4, either share one 22 GB card or use CPU/other placement; record the
  actual resource group separately. Do not mix groups in one table.

The local 11 GB card **can** run TP-3, PP-3 and PP-4 after correct per-rank
resource accounting (see below); the target 22 GB cards give more headroom for
TP-4 and the full matrix.

## Build and install (clean prefix required)

The local host accumulated several candidate prefixes; **start from a clean
prefix on the new machine**. Do not copy the old `/opt/onnxruntime/ndnsf-280-gpu`
libraries blindly: it produced `cuda/cuDNN` and `assembly-worker` path mismatches.

Use the maintained Waf configuration (adapt prefixes to the new host):

```bash
cd NDN_Service_Framework
export NDNSF_RUNTIME_RPATH=/opt/onnxruntime/lib
export PKG_CONFIG_PATH=/opt/onnxruntime/lib/pkgconfig
./waf configure \
  --prefix=/opt/onnxruntime/ndnsf-283 \
  --with-examples --with-tests --install-experiment-fixtures \
  --toolchain-root=/usr/bin --disable-local-dependency-prefix \
  --nac-abe-prefix=/usr/local \
  --onnx-prefix=<onnx-prefix> \
  --ggml-prefix=<ggml-prefix> \
  --llama-prefix=<llama-prefix>
./waf build -j6 --targets=ndnsf-distributed-inference,di-native-provider,DI_NativeRequester,DI_NativeArtifactAuthority,App_ServiceController,di-native-assembly-worker
./waf install -j6 --targets=<same list>
```

Verify before any run:

```bash
PREFIX/bin/ndnsf-di cluster check --config <deployment.json>
ldd PREFIX/bin/di-native-provider | grep 'not found' || true
ldd PREFIX/libexec/ndnsf-di/DI_NativeOnnxAssemblyWorker | grep 'not found' || true
```

The installed prefix must contain the matching `libonnxruntime`,
`libonnxruntime_providers_cuda`, CUDA/cuDNN libs and `di-native-assembly-worker`.
A missing worker gives `DI_PROVIDER_ASSEMBLY_WORKER_LOCATION_MISSING`.

## Model assets and shared source cache

The sealed model is `qwen3-4b-int4-fp16-v1` (36 layers, 8 KV heads,
head dim 128, INT4 block 32, FP16 KV). Keep the original sealed package outside
the run root and reuse one source cache for every cut:

```bash
PREFIX/bin/di-prepare-model-cache \
  --asset-manifest /home/ndn/models/qwen3-4b-int4-fp16-v1/asset-manifest.json \
  --recipe Experiments/recipes/qwen3-4b-q4f16.json \
  --cache-root /var/lib/ndnsf-caches/qwen4b-native
```

Every `prepare-native-deployment.py` invocation below passes
`--model-cache-dir /var/lib/ndnsf-caches/qwen4b-native`. The deployment uses
`model_input.mode=source-cache` and **must not contain a `repo` actor**. The
current code omits `repo` automatically when `--model-cache-dir` is supplied.

## Ready fixtures

`fixtures/` contains small local profiles and their catalogs:

| Fixture | Layout | Providers | Verified locally |
| --- | --- | ---: | --- |
| `tp3` | TP-3 `1:1:1` → KV `3/3/2` | 3 | **COMPLETE** on 11 GB |
| `pp3` | PP-3 `12:12:12` | 3 | **COMPLETE** on 11 GB |
| `pp4` | PP-4 `9:9:9:9` | 4 | **COMPLETE** on 11 GB |
| `tp4` | TP-4 `1:1:1:1` | 4 | candidate; resource budget still needs tuning |

Example prepare and host smoke command (replace paths/namespace):

```bash
PREFIX=/opt/onnxruntime/ndnsf-283
ROOT=/tmp/spec283-tp3
NAMESPACE=/ndnsf/spec283/tp3
python3 Experiments/prepare-native-deployment.py \
  --local-profile-file specs/283-qwen-4b-partition-placement/fixtures/tp3/profile.json \
  --provider-signing ecdsa --offline --prefix "$PREFIX" \
  --asset-manifest /home/ndn/models/qwen3-4b-int4-fp16-v1/asset-manifest.json \
  --model-cache-dir /var/lib/ndnsf-caches/qwen4b-native \
  --work-root "$ROOT" --namespace "$NAMESPACE"

"$PREFIX/bin/ndnsf-di" cluster check --config "$ROOT/deployment.json"
"$PREFIX/bin/ndnsf-di" cluster up --config "$ROOT/deployment.json" --timeout 900 --timing
```

Use MiniNDN (`platform.kind=minindn`) for formal timing; host runs are functional
smoke and their `oracle` is `NOT_RUN`.

## Current results (from evidence/)

All are Qwen3-4B INT4/FP16, one local 11 GB RTX 2080 Ti, source cache, ECDSA
default, two turns of the frozen 32/32 fixture:

| Layout | Providers | Status | Turn 0 total / P50 | Turn 1 total |
| --- | ---: | --- | --- | --- |
| TP-3 `1:1:1` (`3/3/2`) | 3 | COMPLETE | 77.2 s / 265.49 ms | 3.26 s |
| PP-3 `12:12:12` | 3 | COMPLETE | 27.12 s / 23.49 ms | 0.50 s |
| PP-4 `9:9:9:9` | 4 | COMPLETE | 28.73 s / 27.89 ms | 0.58 s |

These are host smoke results, not qualification: no independent token/state
oracle yet, and Turn 0 includes cold assembly.

## Important resource lesson

Earlier "TP-3 cannot fit 11 GB" was **wrong**. It came from multiplying
full-model auxiliary estimates per rank. Current successful fixtures use:

- TP-3 per-rank `weight_bytes=3.0 GB`, workspace/transient 64 MiB,
  activation/KV 32 MiB, safety margin 1.0.
- PP stages use `weight_bytes=2.0 GB` and the same small auxiliary values.
- 4.2 GB/rank is genuinely impossible for 3 ranks (12.6 GB > 11.2 GB).

On 22 GB cards, tune these values from measured resident bytes, not by copying
full-model ceilings. The `weight_bytes` field is an admission budget; it must be
at least the actual consumed rank initializers. Keep `workspace/transient` no
smaller than the measured runtime.

## Code changes already on the branch

- Optional `tensor_equal_alignment` catalog field; default strict whole-head
  split remains. TP-3 equal weights allocate `8 KV heads → 3/3/2`, FFN aligned
  independently.
- TP-3 planner/candidate/role-preparer propagate the alignment flag.
- Local profiles accept 1–4 stages and expand one TP stage into rank roles;
  `--tensor-rank-weights` is variable length.
- Source-cache local deployments omit the `repo` actor.
- `Experiments/run-spec283-qwen-4b-partitions.py` generates the frozen plan
  (71 layouts, 18 network conditions) and validates sealed asset/reference
  lengths.
- Tests:
  - `tests/unit-tests/di-native-tensor-parallel.t.cpp`:
    `ThreeRankEqualAlignmentUsesLargestRemainder`
  - `tests/python/test_spec283_qwen_4b_plan.py`
  - `tests/python/test_native_deployment_preparation.py`
  - all 48 Python tests pass; targeted TP test passes.

## Remaining work

### T01
- Generate the real frozen independent unfused-ORT reference for the 32/32 or
  64/64 workload and record its token/state digest.
- Run the corrupted-asset / wrong-output-length / wrong-state toy rejection
  through the maintained entry.
- Current script only validates asset identity and reference shape; actual 4B
  reference is missing.

### T02
- On the 22 GB machine, rerun TP-3/PP-3/PP-4 and tune TP-4.
- Verify MiniNDN platform, fresh and warm source-cache prepare, Provider
  restart, lease/cleanup.
- Add a 64/64 fixture for the formal screen (current fixtures are 32/32).
- PP-3/PP-4 catalogs need `recipe.declared_cpu_ops` containing the Qwen
  metadata ops; otherwise CUDA session creation fails with
  "nodes assigned to default CPU EP but fallback disabled".

### T03
- Use `Experiments/run-spec283-qwen-4b-partitions.py --phase plan --apply` to
  freeze the 71-layout plan; then materialize PP cuts and the TP weight
  variants.
- Screen the 10 TP candidates and 35 PP-2 cuts; run the 18 network conditions
  only on shortlisted layouts. Keep failures and timeouts in the denominator.
- Keep the fixed placement and automatic placement comparisons separate.

### T04
- Long request, bounded concurrency (the native Requester currently supports
  `independent_requests` with exactly two turns, not four), cancellation,
  cleanup, Pareto and selection rules.

## Known environment traps

1. **Do not reuse a prefix with mixed core/DI/ORT versions.** Symptoms:
   `undefined symbol ...computeNamingDigestBytes`,
   `CUDA Provider not available`, or
   `Invalid handle. Cannot load symbol cudnnCreate`.
2. **Do not copy only `libndnsf-distributed-inference.so`.** Copy a complete
   consistent install (core + DI + Provider + assembly worker + ORT/CUDA libs).
3. The worker path is compiled into DI; a prefix without the worker yields
   `DI_PROVIDER_ASSEMBLY_WORKER_LOCATION_MISSING`.
4. `--declared-cpu-ops`/`recipe.declared_cpu_ops` is required for ONNX CUDA
   Qwen PP catalogs; otherwise session creation fails closed.
5. The storage check counts the run root; all cuts may share the source cache,
   but each run still needs its own artifact/cache root budget. Use a moderate
   `budgets.storageBytes` and clean superseded roots.
6. Do not declare a layout infeasible from catalog estimates alone; verify
   actual rank bytes and placement with a host smoke run first.
