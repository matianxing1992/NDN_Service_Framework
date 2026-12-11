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

## Target machine (confirmed)

This host **is** the handoff target: 2 × RTX 2080 Ti 22 GB (22528 MiB each,
sm_75, driver 580.95.05, no MIG) — GPU0 `09:00.0` `GPU-899de1c2…`, GPU1
`0A:00.0` `GPU-4dda6e5c…`; 16 vCPU, 50 GB RAM, 1.4 TB disk (1.2 TB free).
ORT 1.26.0 is at `/opt/onnxruntime-1.26.0` and the ONNX SDK at
`/opt/onnx-1.17.0`; NFD/ndn-cxx at `/usr/local`; `mn` 2.3.1b4 present;
`pytest`/`mininet` python modules still need installing.

Use the cards as three groups, never mixed in one table:

- **Same-card:** all Providers on GPU 0 (`providerDevices` all `["0"]`,
  `allowSharing=true`).
- **Exclusive:** only `K <= 2` (`["0"]`, `["1"]`) — two cards cannot make K=3/4
  exclusive.
- **Split:** `K >= 3` as 2+1 or 2+2 across the two cards.

History: the earlier evidence in `evidence/` was measured on a single 11 GB
card; TP-3, PP-3 and PP-4 reached COMPLETE there with correct per-rank
accounting. The 22 GB cards give headroom for TP-4 and the full matrix, but
same-card K=4 (≈12 GB weights plus four ORT CUDA contexts) still needs a measured
peak check against the 19.8 GB admission cap.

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

## T00 environment record (2026-12-10, this host)

Confirmed hardware: 2 × RTX 2080 Ti 22528 MiB (GPU0 `09:00.0`, GPU1 `0A:00.0`,
driver 580.95.05, no MIG), 16 vCPU, 50 GB RAM, 1.4 TB disk.

Environment fixes applied before configure:

1. ORT pkg-config file written at
   `/opt/onnxruntime-1.26.0/lib/pkgconfig/onnxruntime.pc` (version 1.26.0);
   configure otherwise failed with `pkg-config: onnxruntime >= 1.20.0` missing.
2. `libgtkmm-3.0-dev` installed (`--with-examples/--with-tests` require
   `--components=all`, whose `uav` component needs gtkmm-3.0).
3. `/etc/ld.so.conf.d/onnxruntime-1.26.0.conf` → `/opt/onnxruntime-1.26.0/lib`
   so installed binaries resolve `libonnxruntime.so.1` without env vars.
4. The global dependency receipt recorded the CPU-backup ORT digest
   (`5bd5bed…`). The CUDA build in `lib/` has `7fe6f33…`; only the
   `libonnxruntime.so` entry was refreshed in place (backup:
   `global-dependency-identity.json.bak-20261210`). No other entry changed.

Artifacts:

- Sealed asset: `/home/featurize/models/qwen3-4b-int4-fp16-v1`
  (`assetId=qwen3-4b-int4-fp16-frozen-export`, 14 files, 5.67 GB), prepared by
  `Experiments/prepare-model-assets.py` inside `/home/featurize/venvs/spec283`
  (numpy 1.24.4, onnx 1.17.0, protobuf 5.29.6 — the recipe pins these).
- Prefix: `/opt/onnxruntime/ndnsf-283` (configure: `--onnx-prefix=/opt/onnx-1.17.0`,
  nac-abe `/usr/local`, ORT auto-detected at `/opt/onnxruntime-1.26.0`).
- Source cache: `/var/lib/ndnsf-caches/qwen4b-native`,
  `entryId=sha256:e177201b163b5b19f9985fb156f0c663302373688bf46429eb2b17c1cc112d2b`,
  `sourceDigest=sha256:a8d986cc…` (matches the recipe canonical graph), 2.7 GB.
- `prepare-native-deployment.py` requires
  `<prefix>/share/ndnsf/stack-install-manifest.json`, which only
  `install_ndnsf_stack.sh` writes; a plain `waf install` is not enough.

### T00 continuation notes

- `waf install` does not install `bin/ndnsf-di` (the Python ops console) or the
  installed wheel set; only `install_ndnsf_stack.sh` does. Its install manifest
  is what `prepare-native-deployment.py` verifies, so T00 must finish through
  the installer.
- The installer rejects `--jobs` values it does not recognize for 50 GB RAM:
  allowed are 1, 2, 4 or 6 (not 12). A full `--with-examples --with-tests`
  build is 1837 waf targets at -j6, roughly one hour on this 16-vCPU host.
- Operator interpreter requirement: `bin/ndnsf-di` must point at an absolute
  Python that imports `mininet` and `minindn`. On this host that is
  `/usr/bin/python3` (the conda Python 3.11 does not have them).
