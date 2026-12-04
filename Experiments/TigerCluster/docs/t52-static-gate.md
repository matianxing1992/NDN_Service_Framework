# T52 iTiger pre-submit static gate (2026-12-02)

Candidate application source: `9607c19a`. The prior `56834a2f` device and
fixture results are retained below. The static gate admits render 315485 and
its pinned CPU reference.

## Gate 1 — frozen candidate and launch inputs

- GGUF assets are frozen and sealed at
  `/project/tma1/ndnsf-di/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8`
  (248,834,257,920 bytes, six files, manifest/SHA-256 recorded).
- The official 1017 tokenizer and the visible-text prompt are fixed for the
  initial reference. Its vocabulary, ordered BPE merges and BOS/EOS match
  the pinned GGUF. The two native tokenizers agree on the five input IDs
  with implicit BOS disabled. The tokenizer is stored alongside the six
  source shards. The frozen deployment and oracle policy bind this digest.
  See the
  [model recipe](../../recipes/deepseek-v41-flash-1017-gguf.md#tokenizer-and-reference-input).
- The pinned independent reference builds and starts. Job 315437 produced the
  installed runtime with per-epoch work measurements at
  `sha256:d6a6c3ce1bdac6aa7367b38e881b994fb6f652961081cab068cc013957443955`.
  Job 315448 verified that digest and ran the bounded CUDA probe. The final
  deployment and policy below bind the rebuilt application image and the
  approved role/rank layout.
- Job 315450 read the actual image's installed release ledger
  (`sha256:035b6ac72127bd83fd30682be706b02b606f86808f92015f13c61ac15e592aad`)
  and ran its native tokenizer. The generated input bundle was byte-identical
  to the local installed tool's bundle
  (`sha256:2ebc221c4edf13b5be549bc048268854fe5133900084f4ede3237e7ac0eac5f1`).
  Both used the pinned five input tokens. Job 315449 had stopped at the
  Apptainer version check. The retry checked the exact build record's packaged
  `1.5.3-3.el8` version and binary digest. Both jobs released their scratch.
- Job 315408 produced a complete first-pass v2 index. The installed indexer
  reopened it after matching all six file lengths and SHA-256 sums to the fixed
  source manifest. It derived 126 inventory groups covering all 40 layers.
  The canonical index pin is
  `sha256:cbf782436715d072fcb12752ab55662848fd0053db7a840c1d3dcd0ac8a13071`.
  The index and inventory were published together and their file digests were
  verified on iTiger. Job 315408 then ended by signal during the redundant
  second scan and logged scratch removal. Its dependent job 315409 was
  cancelled. Jobs 315469 and 315470 verified the `[0,20)` and `[20,40)`
  physical closures with the rebuilt SIF. Stage0 copied 189,873,564,704 B in
  2,989.63 s and independently reopened the copy in 2.66 s. Stage1 copied
  138,238,967,104 B in 169.26 s and independently reopened it in 2.10 s.
  Each role's copy and reopen receipts are byte-identical. Both released
  their job-local scratch and exited cleanly. Render 315485 uses the same
  model manifest, material index, shard lists and layer ranges. Each role's
  exact runtime artifact identity remains bound by the rendered budgets,
  grant and Selection. See `physical-closure-preflight.json` in the render
  review directory.
  The local installed indexer read the real metadata and both sealed indexes
  with the proposed 64 MiB metadata budget. It planned 189,873,564,704 bytes
  for Stage0 and 138,238,967,104 bytes for Stage1. The Stage0 closure includes
  Engram. Both closures include the metadata shard and two intersecting weight
  shards. Cut 24 failed at compressed KV dependency `20 -> 24`, and a 16 MiB
  metadata budget failed at the material index. The local receipts are in
  `results/spec273-pinned-role-index.WC2Q7ieD/`.
- The two-stage Slurm renderer passed with the three-layer fixture and the
  same installed SIF in job 315453. It checked the independently pinned model
  manifest, tokenizer and input, and obtained both role digests from the
  native indexer before validating the rendered config with the installed Ops
  CLI. Job 315452 got through native role planning and stopped at a missing
  `python-ndn` dependency in its host virtual environment. The retry installed
  the repository-pinned host requirements from an offline wheelhouse and both
  preparation jobs released their scratch. Render 315485 uses the completed
  v2 material index and role inventory.
- Fixture job 315455 started the Controller, Authority and both Providers. The
  two original shard closures were staged, reopened and verified. The first
  Requester Selection reached the Provider, where the renderer's full
  `/Model/DeepSeekGgufFixture` registry entry was rejected. The native grant
  loader uses `DeepSeekGgufFixture` for a single-component `/Model/<family>`
  identity. The renderer now emits that family and retains the Model name in
  the catalog, service plan and Authority publication source. The failed job
  reported zero surviving actors and released the role copies.
- Render job 315456 and its managed deployment job 315458 passed the retry
  with the same image, three-layer fixture and oracle limits. The deployed
  configuration SHA-256 was
  `f97bac398628dea8411b3f45eb65f5820d1eb6a83c173299fee4adc241ee77e1`.
- Rebuild job 315461 produced the `9607c19a` application image
  `sha256:f285defc1c546aeb162ff67a41239a23c9bf4fa1c2bc5a82f8530843f3c43d8d`.
  Installed check 315462 verified the image and reproduced the same 97-byte
  input bundle, with release ledger
  `sha256:eda80daca0e98c93414f1881fee5380169eb60993f6d3372967f47ceb6fbf817`.
  Both jobs released their private scratch. The installed check ran on CPU.
- Configuration job 315471 bound that image and the sealed material to the
  exact 40-layer `cut20` review deployment. The Ops configuration seal is
  `sha256:9b877509fc3c238dc40b233655984a4361aad6fc5b1a2e8ad18f38aeee36cebe`.
  The oracle policy binds the two role artifact digests and the proposed
  prompt, context and exactly three generated tokens. Its file hash is
  `sha256:5c8eaa752e25bcef34cb2979f3338379ca090fa785d7b2eb9d942ab014f06740`.
  The reviewed Slurm request names `itiger05` and `itiger06`, with one Ada GPU,
  16 CPUs and 64 GiB of RAM requested on each node. The check validated the
  configured identities, bidirectional routes, grants, capture fields and
  per-role limits. It released scratch without launching inference actors.
  Actual node and device availability remains subject to allocation. The
  rendered inputs and check outputs are under
  `results/spec273-pinned-role-index.WC2Q7ieD/cut20-review-315471/`.
- The RTX 6000 pair could not satisfy the two-node resource request in the
  current allocation snapshot. Render 315485 bound the same SIF, prompt,
  tokenizer, all 40 layers, cut 20, role artifact digests and 64 GiB CPU budget
  to `itiger07` and `itiger08`. It retained both CUDA roles and the 8 GiB
  encoded-weight and 512 MiB graph budgets per role. Its Ops configuration
  seal is `sha256:f2b3bd68e574d756ca9099c5e692833cb73ec862f2298b8dbc4e0a54424c1db8`
  and oracle policy SHA-256 is
  `sha256:c2e8f9f1a020065904a6818d732009443e8929422a102c76137449efba52bcbb`.
  The policy binds the two new Provider names to the original role artifact
  digests. An allocation query on `itiger07` observed an RTX 5000 Ada with
  32,760 MiB and driver `560.28.03` in job 315495. This is the resource
  alternative for the first full candidate.
- The local and iTiger copies of the full deployment, oracle policy and
  installed Ops wheel match their recorded SHA-256 values. The reference
  runner from job 315427 is pinned at
  `sha256:c6307e16d00b0dc008f71eef389fa5c90dea5980221e16f8bfcbc4e312d74799`.
  Before staging, its launcher checks the exact runner, image and four
  `llama.cpp` CPU libraries against their build receipts.
- The frozen sequence has five prefill rows and one row in each of the two
  decode epochs. `OnnxKvStateProbe` records the ingress cut tensors and the
  terminal last-token logits, alongside each role's committed layer tensors.
  With 26 encoded bytes per Provider scalar and 128 KiB of metadata allowance
  per record, the upper bounds are 32,501,656 B per Stage0 request and
  29,157,536 B per Stage1 request. Both fit the native 32 MiB per-request
  capture limit. The largest reference layer record is bounded by 23,402,912 B
  using the independent runner's nine-significant-digit float output. The
  comparator's per-file limit is 32 MiB. The prefill cut carries 409,760 B
  before segmentation and protection. The calculation is in
  `results/spec273-rtx5000-two-node.O4SK352q/full-review-315485/capture-budget-preflight.json`.

## Gate 2 — execute the actual call chain

Available real evidence:

- `llama-cli` loaded the six-shard model and executed prefill (job 315120).
- `ndnsf-di-gguf-runner` standard and `--serve` modes executed the real model
  (jobs 315151, 315186, 315193).
- NDNSF `GgufServeBackend`, `GgufLogitsRunner` and the registered factory created
  and executed a real model request through `input_ids`/`logits` bundles
  (jobs 315205, 315206, 315208, 315214).
- Real expert slices and three-tier supply were read from shard 2
  (jobs 315217, 315218, 315219, 315225).
- The installed CPU expert diagnostic has evaluated complete routed-expert
  gate/up/down samples from layers 7 and 17. It checked identical direct
  and cached results and an independent CPU oracle. The samples cover
  IQ1_M, IQ2_XXS and IQ2_XS. This qualifies the selected expert operation.
- The installed CPU MoE diagnostic has also checked the original layer 7
  text router, routed experts selected for two input rows, and shared expert.
  It compared all selected IDs, weights and both output rows with an
  independent oracle and checked direct and cached equivalence. The fixture
  includes only the routed ranges needed by those inputs.
- The installed expert probe can select a CUDA device and execute the existing
  expert graph with bounded resident weights and graph buffers. Local checks
  used the GGML CPU backend for graph execution and exercised the installed
  probe's unavailable-device error. The later H100 and Ada runs below checked
  actual CUDA execution and sampled device memory for the MoE probe.
- The hybrid CUDA stage factory consumes the slot bound by authenticated
  Selection and passes the configured weight and graph budgets to the same
  backend. It shares the CPU stage's KV and epoch commit path. CPU retains
  attention, Engram, routing and reduction. The Requester seals distinct
  backend ABIs per role for mixed layouts.
- The CPU decoder layer wrapper now uses the authenticated mHC and RMS
  weights on both sides of the attention boundary. It returns the hidden
  and FFN pre-mix required by the next layer. It applies the pinned text
  Engram operation before mHC on layers that declare it.
- The installed CPU diagnostic checks sliding-window attention on the real
  layer 0 tensors and compares prefill/decode with an independent reference.
  A bounded local KV tail survives a chunk boundary.
- The compressed KV producer computes ratio 2 and ratio 1 latent and index
  rows from authenticated weights. A ratio 2 fragment can cross a chunk
  boundary without publishing an incomplete row. The CPU indexer applies
  per-query visibility, selects candidate blocks at 20, restricts the
  refinement at 24, and verifies the source of a shared top-k selection.
  An installed layer-2 run composes compression, index selection, and one
  attention reduction over the window and selected rows.
- `GgufCpuStage` now connects the authenticated CPU layer range. The local
  C++ fixture checks embedding through logits, closed pipeline boundaries,
  per-chunk commits and retry after a final-weight digest error.
- The maintained Provider factory registers the CPU stage backend in a GGML
  build. The runner takes typed local materials and explicit deployment limits,
  accepts a Provider-owned lineage and the predecessor handle on decode, and
  packs the stage edge or final logits before committing local state. The
  state owner remains scoped to one request. The installed C++ fixture
  ran prefill and two decode epochs on a small two-stage model through two
  native Provider runtimes and epoch coordinators. An in-memory dependency
  transport carried the activation and feedback bundles. It checked each
  epoch's logits, sampled tokens, stop propagation and local handle release.
- The installed small CPU candidate also ran two three-token requests on
  MiniNDN with separate Providers (1 Gbit/s and 0.25 ms per router link).
  Both Providers verified grants. Each request matched three protected
  activation objects and three feedback objects by Producer name and
  encoded length, returned the expected token events, and drained naturally.

Call-chain and runtime qualification boundaries:

- The shared Provider preparation dispatcher now resolves a configured
  GGUF Selection to typed local stage materials. Its authenticated attention
  graph admits `[0,20)` and `[20,40)` on the real metadata sample. The
  right-hand ranges beginning at 24 or 37 require compressed KV owned by
  layer 20 and are rejected. The existing `gguf-llama-serve`
  probes exercise whole-model logits. The CPU stage runner now covers the
  local computation and tensor boundary. The mixed Slurm fixture covers
  managed CPU/CUDA placement. A full quantized protected PP request remains open.
- The installed Requester can prepare the GGUF catalog from staged metadata
  without running an NFD transport or model Repo. This check uses a small
  local fixture and exercises preparation only. The planner checks token
  vocabulary, context and EOS against the same pinned metadata before offer
  admission. Per-role state pairs come from the selected catalog, are bound
  into Selection and validated against the generation successor map locally.
- The Slurm Provider owner now stages its selected role closures before
  image inspection and native Provider launch when the deployment sets
  `platform.gguf_shard_source`. It verifies the allocation's `/tmp` mount,
  claims a fresh private directory, invokes the native indexer in the exact
  image for copy and independent reopen, and checks both receipts against
  the manifest. The Provider mounts only its verified shard directory
  read-only. Role closeout releases the directory after owned children drain.
  Full-size staging via this managed path in the final allocation is still
  unqualified.
- CUDA expert numerical equivalence was the earliest unqualified device
  boundary. The maintained base and SIF builders now have a GGML CUDA path
  with locked compiler inputs, ELF closure checks, and an installed native
  probe. Job 315361 found a CUDA 13 ONNX Runtime Provider in the first inspected
  CUDA 12 parent. The recovered base for Spec 272 has the verified NAC closure
  and a CUDA 12 ONNX Runtime build, with `libcudart.so.12.8.90` identical to the
  sealed toolkit's file. The GGML completion can add and seal the matching
  cuBLAS pair in a new base. Device checks then have to demonstrate expert
  supply, execution and peak memory under the sealed resource profile.
  The packed base passed its link and dependency checks in job 315365
  (`bb6de23586a94c8ce01fcaaf488eb38c6bd01fd8bb4c86cc5caa111948b50610`).
  Application job 315380 packed the `5589b491` candidate and checked the native
  entry points. The application SIF digest is
  `a09fc3cfeb823a78eeae4a60b62d4411e4e5c7bd808835bb9fbccd2fb2d87f69`.
  The first standalone material and expert jobs reached the installed loader
  but failed while initializing the default NDN keychain on a read-only home.
  With an isolated job-local writable home, job 315410 ran on an H100.
  It matched the two rows' independent expert IDs and weights, and rejected
  the low weight budget without writing any outputs. The CPU path matched the
  numerical reference. The CUDA output reached 2.02% relative L2 error against
  the frozen 0.02% limit. Job 315411 disabled GGML CUDA fusion and produced
  byte-identical outputs. Independent replay of the original GGUF weights with
  CUDA's `Q8_1` activation blocks and the `IQ2_XXS` integer partial truncation
  reproduced the H100 result within `1.01e-7` relative L2. The CPU `Q8_K` replay
  matched the existing CPU oracle within `6.06e-8`.
  A targeted H100 run in job 315420 rounded activations to CPU `Q8_K`, then
  used on-device dequantization and FP32 projection for routed expert 157.
  It matched both reference rows within `1.43e-7` relative L2 using at most
  50,307,200 managed graph bytes. The CUDA v2 stage applies this path to routed
  experts and retains the shared expert on CPU. The installed v2 image from
  job 315423 (`sha256:4f5338f7cdd713825d7d50aa195a949a946b8bc23094d462d83461cca0b6121f`)
  passed the original layer-7 two-row MoE oracle on an H100 in job 315424.
  The CPU and GPU route records agree byte-for-byte. CUDA relative L2 is at
  most `2.10e-7`. Weight and graph budget failures left no output, and the
  job released its scratch. The CUDA process peaked at 584 MiB in the GPU
  sampler for this fixture. The full stage deployment and resource bounds
  remain open.
- The independent `b11870` reference exposes a graph-evaluation callback.
  Its DeepSeek text graph names the routed IDs and weights, shared expert
  contribution, Engram rows and output, and the post-FFN hidden stream at
  each layer. At cut 20 the reference source is layer 19's `l_out` and its
  FFN pre-mix. The attention and FFN pre-mixes reuse the name `hc_pre` within
  one layer, so observation must distinguish their producer values.
  The reference runner's opt-in oracle output now records full last-token
  logits and both cut tensors per epoch using the typed v3 schema. Its CPU
  scheduler fixture checks prefill and two decode epochs and distinguishes
  the FFN from an attention pre-mix with the same tensor name. The maintained
  Requester `stream_oracle` checks emitted tokens and
  events, while `NativeEpochCoordinator::lastLogitsView` reads the final token
  row for sampling. The GGUF stage packs the cut tensors and commits an
  opaque state handle. The GGUF candidate can now observe the cut, terminal
  logits and sampled token from the committed coordinator epoch using the
  existing private Provider diagnostic writer. `ndnsf-di-gguf-compare` joins
  the exported epochs under the frozen policy, checks logical token prefix
  commitments and protected cut Data identity, and compares the typed tensors
  and Requester result. The installed small CPU MiniNDN case passed in both
  requests and rejected missing epochs, changed Data identities and a changed
  decode logit. The pinned CPU reference now records routing, shared expert
  output and Engram tensors in separate typed per-epoch files. Its scheduler
  fixture checked 126 tensors per epoch, including strided route IDs and
  exact Engram gather IDs, and rejected a missing layer. The installed Provider
  now captures the corresponding values at the actual computation and keeps
  them in the local epoch result until commit. The comparator validates all of
  them against the independent oracle, using each role's owned layer range.
  An installed CPU MiniNDN fixture passed two requests with three epochs each
  and rejected an omitted shared expert field and changed expert IDs at their
  decode epoch. The full-weight comparison remains open.
- The T52 policy requires exactly three generated tokens to exercise prefill
  and two decode epochs. The Waf-installed comparator accepted the two
  previously captured native MiniNDN requests with this bound and with the
  legacy policy. It rejected a matching one-token EOS result at the coverage
  check, and rejected invalid minimums. The receipt is in
  `results/spec273-minimum-epochs.hpc8eHNj/coverage.json`.

- CPU reference build job 315427 linked the pinned reference and reached its
  expected missing-model rejection through the native entry point. The job
  then removed its private scratch. The full-weight reference captures are
  still pending.
- The reference launcher now binds that build receipt to the exact T52 oracle
  policy. Its source preflight admitted the six expected real filenames and
  248,834,257,920 bytes on iTiger. A local six-file fixture exercised copying
  and hashing in one pass, the private Engram shard link, the revision check
  and same-length corruption rejection. The launcher verifies the recorded
  reference executable, SIF and libraries before starting the C++ entry point.
  It exports the raw capture and qualifies the receipt only after three epochs.
  The invocation is in the [model recipe](../../recipes/deepseek-v41-flash-1017-gguf.md#runner-tokenlogits-mode).
- The GGUF stage now emits request-owned cache, payload transfer, managed
  device buffer and stage timing observations. The installed CPU MiniNDN
  fixture verified these counters in each role and matched its three epochs
  against the existing oracle on each of two requests. Job 315448 ran the real
  two-row layer-7 probe using the observation-enabled image on an RTX 6000 Ada.
  CPU and GPU route records match byte for byte. The GPU maximum relative L2
  against the independent oracle was `2.10e-7`, the sampled GPU process peak
  was 520 MiB, both budget rejections produced no output, and the job removed
  its scratch. These measurements cover the expert probe. The installed PP
  roles still need full-model resource and correctness records.

- Job 315458 ran the installed native three-layer PP fixture on `itiger05`
  with Stage0 on RTX 6000 Ada and Stage1 on CPU with direct reads from the
  staged files. Both independent requests admitted the grant and committed
  three epochs. The analytical reference matched every epoch's tokens, logits,
  cut state, routes and Engram data. The comparison rejected an early EOS,
  missing epochs, changed protected Data identity, changed logits, missing
  shared expert data and reordered route IDs. Both requests delivered 6,746
  Data wire bytes of activations and 4,476 of feedback across the two Providers,
  excluding the ingress role's final drain marker. Each request recorded
  53,760 host-to-device bytes and 4,608 device-to-host bytes on Stage0, and
  73,728 bytes of routed file payload on Stage1. There was no model Repo actor
  and both Provider receipts recorded zero artifact retrievals. Requester wall
  times were 0.746 and 0.250 s, with first tokens at 0.611 and 0.110 s from
  submission. The role copies were 265,440 and 266,144 bytes and took 7.93 and
  7.61 s including reread. Both role owners released their copies and the final
  node audit found zero survivors. The receipt is
  `results/spec273-slurm-pipeline.sexYPdnC/qualification/result.json`.
  This qualifies the single-node mixed native deployment on the fixture.

- The subsequent installed CPU MiniNDN cancellation probe waited until both
  Provider coordinators were active before sending SIGTERM to the Requester.
  The Requester exited with `NATIVE_REQUEST_INTERRUPTED` and created no
  result file. It returned no native cancellation receipt, and both Providers
  reached normal coordinator completion about 1.4 seconds after the Requester
  recorded its terminal transition. The first attempt interrupted before
  Stage0's coordinator had started and only observed cancellation at Stage1.
  The first two attempts are retained under
  `results/spec273-slurm-pipeline.sexYPdnC/local-cancel` and `local-cancel-retry`.
  The CLI now closes the stream reader and explicitly drains the Runtime while
  its RequestHandle still owns the native client. Keeping the client alone
  allowed both remote drain acknowledgments, but still timed out locally
  because the open reader held the terminal channel's work ticket. The full
  fix passed `tests/minindn/run-spec273-gguf.py --check-cancellation` with the
  Waf-installed binaries. Both roles fenced and drained. Neither admitted
  completion or committed a decode epoch for the cancelled request. Fresh
  requests on the same boot each matched all three oracle epochs. The final
  repetition took 2.535 and 2.533 s, and all ten processes exited without forced
  cleanup. See `results/spec273-slurm-pipeline.sexYPdnC/local-cancel-maintained-final/result.json`.
  The Slurm application SIF above predates this Requester change. Repeat the
  installed entry check on the rebuilt image before freezing T52.

- The original metadata shard and all six source headers cover the proposed
  `cut20` geometry with context 64. Stage0/Stage1 each use 60 routed matrices
  from the `IQ1_M`, `IQ2_XXS`, and `IQ2_XS` formats. The largest compressed
  expert triplets are 9,400,320 and 10,229,760 bytes. The largest single
  FP32 matrix expansion is 47,185,920 bytes. The largest packed attention
  weights for one layer total 90,496,256 bytes in either role. The Stage1
  output matrix occupies 455,065,600 bytes. The runner's state reservation
  formula charges 2,768,920 and 2,703,360 bytes, respectively. These static
  inputs exclude allocations by GGML, CUDA and the process. Bounds and source
  identity are in `results/spec273-pinned-role-index.WC2Q7ieD/cut20-budget-lower-bounds.json`.
  Summing the routed expert tensor groups in that inventory gives 63,205,539,840
  and 68,867,850,240 bytes for Stage0 and Stage1. Either expert set alone exceeds
  one 48 GB RTX 6000 Ada. An 8 GiB encoded-weight limit on each role would bound
  this part of device residency to 13.6% and 12.5% of the respective routed
  expert sets. The allocation still needs separate limits for compute buffers
  and measured host and device peaks.

- The five-token request sends 409,760 tensor bytes at cut 20 in prefill and
  81,952 bytes on each of two decode epochs before bundle encoding and NDN
  protection. The calculation includes four 5120-wide float32 hidden streams,
  four float32 FFN pre-mix values, an int64 position and an int64 token ID for
  each row. The last Provider samples its local logits and publishes feedback
  for the next epoch. The 129,280-wide vocab projection, KV, expert weights
  and Engram rows stay with their owners. The current allocation supervisor
  starts and verifies Providers in order, so the serving deadline must cover
  both complete role copies and reopens as well as the requests and closeout.

- Timed managed GGUF deployments sample Linux `read_bytes` and `VmHWM` from
  each admitted native Provider. The role receipt identifies the process and
  clock domain. Match that domain to the role's native request statistics and
  bracket each request with adjacent samples. Report bounds on block reads per
  generated token when the sampling intervals overlap request boundaries.
  The counters include block I/O from the whole Provider process, so use the
  routed weight payload and cache counters to explain the weight path. Keep the
  initial staging reads separate. Slurm step `MaxDiskRead` includes bootstrap
  and image activity. Use the same role's Slurm `MaxRSS` and `gres/gpumem` as
  step high-water observations, alongside the runner's managed buffer peaks.
  The host deployment suite passed 969 tests, including real process ownership
  sampling and stale PID proof rejection. The Ops wheel
  `sha256:ae70c89f95fba9e0a8d5d5c636809f0bedfbbe93d6426305e070d25f34c04e5e`
  ran from isolated installed environments locally and on iTiger. Jobs
  315467/315468 launched fixture allocation 315472 on the new SIF. An
  independent oracle matched all three epochs in both requests (0.820 s and
  0.255 s from Requester start to completion). The CUDA and CPU Providers
  yielded 202 and 90 samples with matching native clock domains and both
  drained without forced cleanup. Their first request had read bounds of
  0–12,288 B per Provider. The CUDA role's Slurm `gres/gpumem` sample was zero
  in this short run, so the trial did not establish a device-memory peak.
  See `results/spec273-ops-resources.U1UzSmkn/fixture-315472/`.
- Fixture allocation 315484 exercised two CUDA roles on `itiger07` and
  `itiger08` with the same SIF. It validated both actual 64 GiB role cgroup
  limits, the bidirectional protected edges and natural cleanup on both
  nodes. Two requests matched six oracle epochs in total. Their Requester
  wall times were 0.828 s and 0.196 s. Each request carried 6,740 activation
  Data wire bytes and 4,470 feedback Data wire bytes. Feedback received by
  the ingress at epoch `n + 1` was reconciled with publication by the terminal
  at epoch `n`, including the terminal stop feedback. The stage-to-stage
  statistics exclude the ingress's separate final drain marker. Slurm again
  reported zero GPU memory for these short role steps. Results are in
  `results/spec273-rtx5000-two-node.O4SK352q/fixture-315484/`.

- Before staging, the timed GGUF owner checks the Slurm per-node memory
  request against the smallest observed cgroup v2 `memory.max` in its
  ancestor chain. A smaller observed cap rejects admission. CUDA placement
  still verifies the actual GPU UUID in the role step, and the Provider's
  resource observer supplies CUDA free memory to Selection. Job 315476
  imported the exact rebuilt Ops wheel in a real `srun` step and measured a
  4 GiB allocation and a matching 4 GiB cap. The local deployment suite
  passed all 970 tests, including a tighter ancestor and job-identity check.
  The host wheel used for the cgroup qualification is
  `sha256:fd3c151525104b5cf461a431ad1dc651f0a9a7ca642d1e1baf575ef023f8507d`.
  The full deployment still needs the memory receipt from each selected role.

- The timed GGUF Provider observer now also queries the host GPU driver for
  process memory. It matches the native child PID and the UUIDs already
  admitted by the role step, timestamps GPU readings separately, and bounds
  each query to the existing 250 ms interval. The observed process high-water
  samples complement the native exact peaks for managed weights and graph
  buffers. Deployment tests passed all 971 cases. The installed host wheel
  digest is `sha256:5a90ef060b85186313acad2552ff288d0da44939ce43b67bd5d93eb99f760f46`.
  Managed two-node fixture 315499 matched all six reference epochs and
  released both nodes and role copies. The host driver samples observed
  312 MiB per native CUDA Provider, across 180 Stage0 samples and 77 Stage1
  samples. Both role cgroups admitted 64 GiB. Activation and feedback byte
  counts again reconciled across both peers. See
  `results/spec273-rtx5000-two-node.O4SK352q/fixture-315499/`.

- Three alternating installed MiniNDN pairs compared `Experimental@8f719e8c`
  with the CPU `56834a2f` candidate. Qwen hybrid ran two 32-token turns in each
  boot and passed the unsplit reference. Wan PP passed the native video oracle
  with 18 actual ORT calls per boot, both with a cold model cache and after
  reopening it. All 18 boots closed without forced cleanup. Provider receipts
  used ORT CPU and contained no GGUF counters or stage spans. The respective
  Requester wall medians were 14.57/14.41 s for Qwen, 16.08/15.86 s for Wan
  cold and 6.13/6.23 s for Wan warm (baseline/candidate). Qwen's warm decode
  through terminal completion was 8.72 tokens/s for both. Its warm first token
  took 0.409/0.436 s. The added wait appears before Provider execution in these
  samples. The object-key publication phase accounted for part of the delta,
  and no causal regression was isolated. The first two harness attempts reached
  a Wan evidence-field mismatch and then a candidate dynamic-loader error.
  The successful repetition used the actual Wan ORT evidence and a private
  loader cache for the pinned installed CPU GGML SDK. Results include startup,
  cache counters and sample ranges in
  `results/spec273-runtime-work.tH9xeIoN/dense-matched-summary.json`.

- The Waf-installed `9607c19a` Requester repeated the same local Qwen hybrid
  and Wan PP cases. The first preparation attempts stopped at missing
  installed tools or an incompatible preparation interpreter. The recovery
  installed the required Waf targets and reused the ONNX 1.17 fixture tool
  environment. Qwen matched both 32-token turns against the unsplit oracle
  (15.25 s in the Requester, with a 0.433 s warm first token). Wan passed the
  cold and reopened-cache video oracle (15.16 and 6.32 s). Its two boots each
  made 18 actual ONNX Runtime CPU calls. All three boots drained naturally
  and exercised the existing dense runner. This is one repeat on the new
  Requester alongside the earlier matched performance samples. See
  `results/spec273-dense-current.IW3Q7MTc/dense-runs-final/`.

## Gate 3 — all static issues closed

Static review passed on 2026-12-02 for the render 315485 two-node deployment,
application SIF `f285defc1c546aeb162ff67a41239a23c9bf4fa1c2bc5a82f8530843f3c43d8d`,
and Ops wheel `5a90ef060b85186313acad2552ff288d0da44939ce43b67bd5d93eb99f760f46`.
The physical closures, material and runtime artifact pins, frozen input,
oracle capture limits, actor entry points and protected epoch edges have
been reviewed against this candidate. The installed two-node fixture passed
the same CPU/CUDA runtime, resource capture and cleanup paths. The CPU
reference launch is bound to the pinned runner, policy and model manifest.
Its recorded library names match the loader's actual SONAME targets.
The pre-submit gate admits these launches. Runtime qualification still
requires the actual allocation, all six full candidate epochs and the
independent reference, resource observations and final cleanup.

## Resource note

At gate close, `itiger07` was idle and `itiger08` had 40 free CPU cores and
four RTX 5000 Ada GPUs outside running allocations. The candidate requests
one GPU, 16 CPU cores and 64 GiB per node. Slurm admission and the native
role preflight establish the actual resources used.

## Full-model qualification

Slurm accepted independent CPU reference job 315503 and deployment owner job
315504 after the gate closed. The qualified Ops entry point started child
allocation 315505 for render 315485. Slurm allocated 16 CPUs and 64 GiB of
RAM on each of `itiger07` and `itiger08`, with two RTX 5000 Ada GPUs total.
The independent reference received 16 CPUs and 140 GiB on `itiger10`.

The Stage0 owner receipt binds boot `8a556454b0b3425093f34b660d48993e`,
step `315505.12`, and the sealed Ops configuration to `itiger07`.
It shows a 64 GiB cgroup limit and starts staging with 15,246,680,080,384 B
free on the job-private XFS NVMe mount. Stage1 admission follows Stage0
readiness. The full workload remains open until both 40-layer PP requests
match the independent CPU reference in all six epochs and the transfer,
resource and natural cleanup checks pass.

Reference job 315503 staged the first two shards (39,541,561,888 B) before
its owner paused in NFS `openat`. Read-only host probes 315503.0 and
315503.1 found the same blocked process. The latter recorded zero cgroup
OOM events. Slurm marked `itiger10` as draining after a node health check
failed. Slurm accepted CPU-only fallback
315512 with dependency `afternotok:315503` and cancellation if that
dependency becomes impossible. The fallback excludes the two deployment
nodes and the unhealthy nodes `itiger10` and `itiger11`. The batch script,
reference launcher, model manifest, oracle policy and runner pin match the
original reference. It requests the same 16 CPUs, 140 GiB and five hours.
The reference still verifies its dependencies and all six shard hashes
on the allocated host before launching the native runner.
Job 315503 resumed writing the third shard while the node was still
draining. Job 315512 remains pending on the failure dependency.

Full deployment 315505 reached both native Providers after processing
189,873,564,704 B for Stage0 in 4,013.48 s and 138,238,967,104 B for Stage1
in 369.65 s, including independent reopens. Both Providers accepted the
Request, and the Requester acquired both grants. Its first failure was at
`ACK_CLOSED`, when fixed assignment publication passed the full profile
label `IQ2_XXS+IQ4_NL` to `nativeModelPathFacts`. The underscore and plus
sign are outside the NDN model path atom grammar. No inference epoch
completed. Both Providers exited naturally and released their private copies.

The renderer rejects malformed quantization labels before any filesystem
or Slurm preparation. The corrected profile uses `iq2-xxs-iq4-nl`. This
changes the sealed recipe and corresponding role artifact identities.
The native MiniNDN fixture used the corrected label with the same
installed application source, published the fixed assignments under that
component, matched all six fixture epochs and released all ten processes
without forced cleanup. The failed deployment evidence is saved under
`results/spec273-rtx5000-two-node.O4SK352q/full-runtime/`.

The retry review admits render 315533 with application SIF
`f285defc1c546aeb162ff67a41239a23c9bf4fa1c2bc5a82f8530843f3c43d8d`
and the same installed Ops wheel. Its configuration seal is
`sha256:ef64ded805b1481d3a56b67e0888023692b8fbf84ecf480c109c7e8d8a723913`.
The render passed the native catalog and cluster checks and released its
scratch. It selects one RTX 6000 Ada on each of `itiger03` and `itiger06`,
with the identical per-node and per-role budgets. The profile delta is
the deployment identity, node addresses, GPU type and path-safe label.
The physical role ranges, six-source material pin, shard names and byte
closures match the original gate. The role artifacts and Producer names
are resealed and matched to the new comparison policy.

The comparison policy for that deployment is
`sha256:634187e93d61fd74c10963994fbf112c49876e73c88994c05bccfebe508407ab`.
Only its candidate `participants` differ from the pinned CPU reference
policy. The independent runner uses the same model digest, revision,
tokens, context, cut and exact three epochs. The native comparator binds
the independent capture to the same model and checks the new candidate
participant identities separately, with the original numerical tolerances.

Deployment 315535 verified both full role closures and published the
fixed role assignments using the corrected label. Stage0 entered the
prefill computation and failed at `GGUF_CPU_ENGRAM_WORKSPACE`. Neither
role committed an epoch. The setup recorded 2,364.87 s and 2,501.97 s
for the two role copies and independent reopens. Both final node audits
reported zero actors and both role copies were released.

The sealed index has a 108,134,400 B Q5_K projection and an 81,920 B
F32 gate at each of Engram layers 1 and 14. The 64 MiB Stage0
`layer_workspace_bytes` limit could never admit even the projection.
A local sizing probe replayed the production ggml graph and workspace
calculation with eight threads. Including the block scratch, token
buffers, graph metadata and plan workspace, it measured 113,680,448 B
for one row, 114,545,216 B for five, and 127,300,512 B for all 64.
An installed native five-row probe with the compact authenticated
Engram fixture and original projection passed at 160 MiB. The four
rows with an independent reference remained within 1.50e-6 absolute
error. The five-row probe exercised the operator capacity, and the
eight-thread sizing used the actual full-model tensor geometry.

The next profile admits a 160 MiB Stage0 layer workspace within the
64 GiB host allocation. The static scan of other fixed allocations
found at most 90,496,256 B of attention weights, 10,813,440 B of
indexer weights, 10,619,392 B of compressor weights, and 24,330,240 B
of shared expert weights per layer. The terminal projection is
455,065,600 B. These counts exclude the graph and live activation
overhead, which remains subject to the existing per-operator bounds.
Raw accounting, logs, and the exact Engram sizing receipt are under
`results/spec273-rtx5000-two-node.O4SK352q/full-runtime-315533/`.

The retry review admits render 315566 with Ops configuration
`sha256:4673ee27448c538fe16d0e713066739d318daaf73cacad4846a5a91d1a35d7ee`
and candidate oracle
`sha256:816ecfd1f116289032c86c6a5706a9555e50338b46762b1b1930d6bd7f4b9d0a`.
The native plan recomputed both role artifact identities. The service
manifest carries the verified per-role CPU limits, the six-file material
pin and the same authorized source-file mode. The CPU reference policy
still matches all fields other than candidate participants. The released
render keeps the verified SIF and Ops wheel, with one RTX 6000 Ada and
64 GiB of RAM requested per node on `itiger03` and `itiger06`.

At 22:29 CST, the original reference on draining `itiger10` had written
101.08 GB and needed an average of about 21 MB/s for the remaining copy
within its job limit. Its observed post-stall rate was about 7 MB/s.
The operator released fallback 315512 from its failure dependency and
excluded `itiger03`, `itiger06`, `itiger10`, and `itiger11`. Slurm
started it on `itiger02` with the original 16 CPUs, 140 GiB and five-hour
request. The original reference continued running during the handover.
The fallback passed its startup hash checks and Slurm observed 22.25 GB
of writes after 79 seconds. The collector accepts a completed reference
only after validating its workload, six-shard byte count, policy digest,
three epochs and scratch release.

Job 315512 completed on `itiger02` with exit 0 after 15 min 31 s.
It staged and checked 248,834,257,920 B in 811.10 s and ran the pinned
independent CPU reference in 87.87 s. The observed child peak was
135,097,208 KiB. The independently verified capture contains tokens
`[11111,16,1]` and all three epochs. Each epoch has 129,280 finite
logits, both declared cut tensors and 126 typed per-layer tensors
covering all 40 layers and both Engram layers. The logical context is
64 and the upstream CPU runner reports a 256-position allocation.
The job released its private NVMe copy. The reference and its receipt
are in `results/spec273-rtx5000-two-node.O4SK352q/full-runtime-315566/`.
The slow reference job 315503 was cancelled after this verification.

Deployment 315568 reached Stage0 staging on `itiger03` at 22:40 CST.
Between roughly 22:48 and 22:53 its Slurm step advanced from 3.66 GB to
3.85 GB written. At that rate the remaining Stage0 copy alone exceeds
the 02:58 job deadline, before the separately started Stage1 copy.
A scoped sample of the native index process recorded blocked file I/O
and 3.64 GB of writes on the allocation's NVMe mount. The step had used
only 14 seconds of CPU. This boundary is material transfer before
Provider readiness. The sample does not identify which storage service
caused the wait. A follow-up render on the same host also stalled during
startup. The original deployment remains active during recovery.

Render 315579 completed on `itiger02` in 29 seconds and released its
scratch. It admits one RTX 5000 Ada per node on `itiger07` and
`itiger08`, where deployment 315505 previously copied and independently
reopened the same role closures. That run took 4,013.48 s and 369.65 s
for Stage0 and Stage1, respectively. The new Ops seal is
`sha256:18ee719f5f2b932be76a9e991b1ff33b016dc9edc6eec4a37dfdfea7d83ba2d7`
and the candidate oracle is
`sha256:2ca660133efabf5a9ec3fa6303be902f0962bad6593146ba4a13e41cb1966662`.
The profile comparison found only the deployment identity, node
endpoints and requested GPU model changed. The same application SIF,
Ops wheel, path-safe label, role artifact digests and 160 MiB Stage0
layer workspace remain pinned. The participant identities were rebound
to the new deployment and the remaining policy fields still match reference
315512. The native plan recomputed the same cut and byte closures, and
the catalog, manifest and artifact names agree. Keep every acceptance
check, including the two real requests and the nonforced cleanup.

Owner 315580 started deployment 315581 on the two RTX 5000 Ada nodes at
22:54 CST. The superseded renderer 315577 was stopped after the
verified render completed. In deployment 315581 the first SIF copy
on `itiger07` completed in 37 s. The second copy on `itiger08` had
written about 1.08 GB by 23:08 and had not reached native admission.
The original deployment had written 5.48 GB of the Stage0 closure by
the same time. Both allocations remained active.

The affected nodes and `itiger02` mount `/project` as NFSv4. Bounded
direct reads of the second GGUF shard from the allocated `itiger06`,
`itiger07` and `itiger08` tasks did not finish within the diagnostic
budget. A read of 64 MiB from the same offset on `itiger02` finished
in 0.118 s. The staging counters and read probes locate the stall before
the model runner. The underlying storage or network cause remains
unresolved and neither GPU deployment has passed qualification.

Both SIF copies eventually completed in deployment 315581. After NFD,
Controller and Authority reached readiness, Slurm rejected GPU step
`315581.16` with `Unable to layout tasks on given cpus` under
`--cpu-bind=threads`. Stage0 had no Provider receipt or committed
material. Both node audits reported ZERO and the owned services exited
without forced cleanup. Deployment 315568 remains active on its frozen
Ops wheel.

The corresponding scheduler-launch code and tests are absent on
`origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421`.
The NDNSF allocation owner now delegates the GPU step's CPU pool to its
Slurm cgroup. The container launcher applies the existing role partition
to that pool. Job 315583 observed the same 16 CPUs for a CPU step using
thread binding and a GPU step using `--cpu-bind=none`. The role could
restrict its mask to the same eight CPUs and the GPU remained visible.
The old GPU layout also passed in that allocation, so the probe verifies
the alternative path without reproducing the failed placement. The new
Ops wheel `sha256:3304cf72d5fc71822a1809c9309d40ee14642aeb7700891944b51d184d0b52c6`
changes only the allocation module and its wheel record. Keep the
installed, two-node fixture as the next check for this wheel.

All 971 host deployment tests passed. The installed wheel rendered
the two-node fixture in job 315585. Before its allocation started,
`itiger07` assigned all its GPUs to other jobs and Slurm forecast a
start beyond the fixture owner's time limit. The operator cancelled
pending job 315588 and verified that no allocation had started. To
exercise the wheel in that scheduler window, render 315589 placed
the original small workload on two distinct RTX 5000 Ada GPUs on
`itiger08`, with an eight-CPU allocation. It kept the same application
SIF, model, prompt and independent oracle.

Job 315591 completed in 2 min 16 s. Both installed CUDA Providers
used CPUs from the same allocated pool as the CPU-bound services
and each received a disjoint two-CPU subset. The GPU UUIDs were distinct.
The independent comparator matched all six epochs over two requests
taking 0.890 s and 0.253 s. The Providers released their staged
material and the final host audit reported ZERO. See
`results/spec273-rtx5000-two-node.O4SK352q/ops-cpu-pool.GRji8t95/single-node.9vri61fp/fixture-315589/`.
This evidence covers the installed step binding and small workload on
one node. The full-model two-node qualification remains open.

### Latest live observation (2026-12-03 00:29 CST)

Full deployment `315568` is still `RUNNING` on `itiger[03,06]` after
`2:01`. Slurm reports Stage0 step `315568.2` running for `1:53:40` with
`TotalCPU=00:00:00`, i.e. no CPU progress; the stage0 staging receipt remains
`STAGING` with no committed material. `315568.13` exited 1 and `315568.15`
timed out with exit 124. The job deadline is still ahead, so it is left running;
no inference epoch has started and no T52 result is claimed.

A full retry requires a new render with the CPU-pool Ops fix and free GPU
capacity on two nodes. The current job continues to use its frozen old wheel.

### New-wheel full retry (job 315617)

The stalled 315568 was cancelled and replaced by allocation 315617 on the same
two RTX 6000 nodes using the CPU-pool Ops wheel
(`sha256:3304cf72d5fc71822a1809c9309d40ee14642aeb7700891944b51d184d0b52c6`).
The retry reused configuration seal
`sha256:4673ee27448c538fe16d0e713066739d318daaf73cacad4846a5a91d1a35d7ee`,
with a fresh boot id. Stage0 and Stage1 both staged and independently reopened
their role closures; both installed CUDA Providers reached boot-ready. The
Requester acquired Selection/ACK and began the first request.

The first real full-model token was produced (` Paris`), after which the
Requester failed with:

```
NATIVE_REQUEST_STAGE_FAILED code=NATIVE_STREAM_FAILED boundary=stream
NATIVE_STREAM_FAILED domain=provider boundary=stream
message=Core stream failed: stream event gap exceeded retry budget
```

Both Providers then observed cancellation and stopped naturally; the run
reached a real inference step but did not complete the two-request/six-epoch
acceptance. The staged material was released; no forced cleanup.

The request renderer did not emit `interest_lifetime_ms`/`max_event_retries`, so
the Requester used the generic 3x500 ms gap budget. Stage0's first full-model
continuation took about 6.3 s, which exceeds that budget. The renderer now emits
the protocol's maximum bounded values (`interest_lifetime_ms=5000`,
`max_event_retries=8`) and validates them against `StreamRequestOptions`.
Render 315643 sealed the updated candidate
(`render-315643/deployment.json`). A full retry now requires two free RTX 6000
nodes; at the time of this record itiger02/03 had all GPUs allocated and
itiger06 had only one free.

### Full-model request completion and oracle rejection (job 315644)

The re-rendered candidate with the 5 s x 8 stream gap budget ran as job
`315644` on `itiger[03,06]`. Stage0 and Stage1 staged and verified their
closures, both Providers reached ready, and the Requester completed **two
requests** with natural exit, no forced cleanup, and node audits `ZERO` on both
nodes. Both turns returned:

```
{"schema":"NDNSF-DI-FINAL-V1","finishHint":"MAX_TOKENS",
 "finishReason":"max_tokens","text":" Paris. The",
 "tokenIds":[11111,16,455]}
```

The frozen reference `315512` instead generated `[11111,16,1]` (EOS on the third
token). Running the installed comparator against the new captures and the
frozen oracle policy rejected the candidate at the first layer oracle tensor:

```
{"matched":false,"matchedEpochs":0,
 "reason":"layer value outside tolerance: ffn_moe_weights_scaled-0 at 0"}
```

The layer-0 routed weights differ by up to about `3.2e-4`, while the frozen
`routeWeightAbsoluteTolerance` is `1e-6`. The failure is therefore a real
numerical/reference mismatch, not a stream or lifecycle failure. The first two
tokens agree, then the final decode diverges to token 455 instead of EOS.

The upstream `llama.cpp` BF16 gate path multiplies BF16 weights by a
BF16-rounded activation in `ggml_vec_dot_bf16` with float accumulation. The
candidate router previously used FP32 activations and a double-precision dot.
That was corrected in `90bf5673` to round the activation to BF16 and accumulate
in float when the router tensor is BF16. The fix needs a new candidate SIF and a
new full run before the comparator can be re-evaluated.

### Diagnostic overlay (not a candidate)

To test the router-precision fix without rebuilding the frozen SIF, a 300 MiB
Apptainer overlay was created with the locally built
`libndnsf-distributed-inference.so` at `/opt/ndnsf-di/current/lib/` inside the
old `app.sif`. The local library hash and the overlay-visible hash are both
`sha256:943a6ffb3c7bbac584894da53f6b50f3a3e614ac708dca39416176e8781d65aa`.

This overlay is **diagnostic only**: it is not a rebuilt candidate, not covered
by the SIF source seal/build record, and its results cannot be used as T52
qualification. A diagnostic deployment using the wrapper
`/project/tma1/ndnsf-di/apptainer-overlay` was submitted but is pending on
`itiger06` availability; no result is claimed. The proper candidate path remains
a source-sealed SIF rebuild followed by a new render and oracle comparison.

### Router-fix SIF and candidate (2026-12-03)

The frozen SIF was rebuilt from a source seal derived from the earlier
`9607c19a` workspace set with the current router file substituted:

- build job `315845` completed `BUILT_UNQUALIFIED`;
- new SIF: `runs/spec273-router-fix/app.sif`
  `sha256:2b76d40543491f146796dbe8f01bc7f4cce6e0ad26efef564eb4ca7ab70d21b7`;
- installed-input verification `315901` passed and reproduced the same
  97-byte input bundle hash `sha256:2ebc221c...`;
- render `315902` sealed deployment
  `cut20-1017-rtx6000-315902` with the new SIF and router fix;
- deployment owner job `315903` is pending because `itiger06` is still in
  DRAIN; no result is claimed.

This is a proper source-sealed candidate, unlike the earlier overlay. It still
must run the two requests, pass `ndnsf-di-gguf-compare` against the frozen
reference, and pass resource/cleanup reconciliation.

### Router-fix RTX 5000 candidate attempt (315914)

Render `315908` bound the router-fix SIF to `itiger08` and `itiger11` with one
RTX 5000 each. Deployment `315914` reached both native staging steps, but after
about 1 h 55 m the Stage0 and Stage1 staging steps (`315914.2/.4/.6`) still had
`TotalCPU=00:00:00` and no role receipts. The job was left running only within
its deadline; this is the same shared-storage staging stall seen on the earlier
RTX 6000 attempt, not a model result. No T52 qualification is claimed.

The self-contained iTiger skill and the portable-deployment guide now record
this failure mode and the requirement to choose the execution site from measured
memory/disk capacity.

### Scheduling-monitor and identity corrections (2026-12-03)

- Job `315909` was terminated by the owner after `sacct` could not reach the
  accounting database even though `squeue` still had the live allocation. The
  adapter now treats a live queue row as authoritative when accounting fails;
  the owner must not cancel a healthy allocation on an accounting-only error.
  Covered by `tests/container/unit/test_slurm_deployment.py`.
- The render identity string `cut20-1017-rtx6000-315908` still says `rtx6000`
  while the actual allocation is `rtx_5000` on `itiger08`/`itiger11`. This is a
  naming/identity mismatch in the renderer profile; the device itself was
  verified by Slurm. A later render must derive the device token from the
  profile or explicitly document the legacy label.
- Polling must use `find "$root" -name receipt.json` without a shallow
  `-maxdepth`; previous shallow probes could not distinguish a missing receipt
  from a deep one.
- Current candidate remains render `315908` / job `315914`; no T52 result is
  claimed while its staging steps are still running.

### Shared-storage staging stalls (consolidated)

| Attempt | Render / job | Nodes | Observation | Outcome |
| --- | --- | --- | --- | --- |
| 315568 | 315566 | itiger03,06 | Stage0 `STAGING`, `TotalCPU=00:00:00` for >1 h | cancelled after no committed material |
| 315914 | 315908 | itiger08,11 | Stage0 `STAGING` ≥56 min, stage1 no receipt | left until deadline; no inference |
| 315986 | 315980 | itiger08,10 | Stage0 `STAGING` ≥56 min with `TotalCPU` non-zero (about 2:17 at 10:37), stage1 waiting for Stage0 readiness | still running at this record |

All three share the same **material transfer/reopen boundary**, not a model
failure. Stage1 admission correctly waits for Stage0 readiness, so a Stage0
stall occupies both nodes. The next attempt must first change or pre-stage the
transfer path rather than repeat a whole-file copy from `/project` NFS.

The render identity for 315980 is `cut20-1017-rtx5000-315980` and the job is
`315986` on `itiger08`/`itiger10`; the earlier "current candidate 315908"
statement is superseded. The node-side staging exception now records
`gguf_staging.phase=STAGING` and `outcome` before mapping status, preserving the
first boundary.

`315986` must not be treated as PASS. The only staging success criterion is
both role receipts at `gguf_staging.status=VERIFIED` with independent reopen
receipts equal to the copy receipt, followed by two request/six-epoch oracle
comparison.

### Router-fix full run 315986: two requests completed, oracle still rejects

Deployment `315986` (render `315980`, `itiger08`/`itiger10`) completed after
1:27:50. Both Providers reached `SERVICE_STOPPED` with zero surviving actors;
the Requester exited 0 after **two requests**. Both outputs were:

```json
{"schema":"NDNSF-DI-FINAL-V1","finishHint":"MAX_TOKENS",
 "finishReason":"max_tokens","text":" Paris. ","tokenIds":[11111,16,223]}
```

The frozen reference `315512` produced `[11111,16,1]` (EOS). The comparator
again rejected the candidate. The first layer-0 routed-weight difference is now
about `4.3e-4` (`ffn_moe_weights_scaled-0`), still far above the frozen
`1e-6` route tolerance; layer-0 top-K rows were sampled and matched the reference on the inspected values; this is not a claim for all 40 layers.
The third token changed from the pre-fix candidate's 455 to 223, so the BF16
router change affected the result but did not close the oracle boundary.

Evidence:
`runs/spec273-router-fix/render-rtx5000b/render-315980/evidence/cut20-1017-rtx5000-315980/9e4c07e34e594b24bfc7224ce0774a85/`.

This is the strongest current T52 result: a source-sealed SIF, two completed
requests, zero actor cleanup, and a reproducible oracle mismatch at layer 0.
T52 is still IN_PROGRESS; the remaining work is numerical agreement, not
lifecycle or staging.

### F32-router candidate 316126: staging verified, image inspection CPU pool failure

Render `316124` (SIF `f7988d01…`) reached Stage0/Stage1 `gguf_staging=VERIFIED`
but Stage1 failed before service start with
`IMAGE_INSPECTION_HOLDER_EXIT:1` and output
`CONTAINER_ALLOCATED_CPU_POOL_TOO_SMALL`. The node's observed CPU pool was
smaller than the configured `node.cpus=16`; this is a resource-binding failure,
not a router/numerical result. No inference or oracle comparison ran.

The F32-source-precision router change (`5db10c3b`) therefore remains untested
end to end. A retry needs either a node allocation with at least the configured
CPU pool visible or a profile with a smaller node CPU requirement.

### F32 router retry 316153 and first layer-0 observation

Job `316153` (render `316124`, SIF `f7988d01…`) completed two requests in
0:48:12 with both Providers `SERVICE_STOPPED`, Requester `COMPLETE` and zero
surviving actors. Outputs were again `[11111,16,223]`, and the layer-0 route
weight maximum difference improved only from about `4.3e-4` to `3.2e-4`; the
oracle still rejects. F32 source precision alone does not explain the gap.

The observation gap is now closed on the reference side: reference job
`316183` captured `hc_attn_pre-0`, `hc_ffn_pre-0` and `ffn_norm-0` in
`/project/tma1/ndnsf-di/ref-hidden-316183/layers/epoch-0.json` using the
`83667189` runner. The candidate observer and layer-0 captures are committed
but are not yet in the deployed SIF; an overlay diagnostic is pending on free
RTX 5000 nodes. No T52 result is claimed.

### Reference hidden capture and candidate-capture attempt

Reference job `316183` completed with the extended runner and wrote
`hc_attn_pre-0`, `hc_ffn_pre-0` and `ffn_norm-0` under
`/project/tma1/ndnsf-di/ref-hidden-316183/layers/epoch-0.json`. The runner
change is commit `83667189`.

The matching candidate capture was attempted as an overlay diagnostic because
the deployed SIF predates the observer. The first attempt (`316187`) was killed
by the same `sacct` accounting outage; the installed operator adapter was then
patched with the live-queue fallback (`15e6d275`), but the retry could not start
because another operation still owned the deployment (`DEPLOYMENT_BUSY`).
No candidate hidden tensors or T52 pass exist yet.
