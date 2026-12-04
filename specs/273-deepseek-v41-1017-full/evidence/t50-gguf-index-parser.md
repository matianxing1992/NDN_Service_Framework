# T50 · GGUF shard index parser

2026-12-01. Source `spec273@64c36e63`.

## Implemented

- `deepseek-v41-gguf.{hpp,cpp}`: GGUF v3 reader for magic/version, scalar and
  array metadata (arrays reduced to `<array>`), `general.alignment`, tensor info
  table, and tensor data start after the aligned tensor-info table.
- Supported tensor block layouts for the relevant GGUF types (including
  `IQ2_XXS` 256/66 and `IQ4_NL` 32/18); unsupported types fail closed.
- Rejects bad magic/version, duplicate metadata/tensor names, unsupported type,
  misaligned/out-of-bounds/overlapping tensor data, truncated headers/strings,
  and duplicate metadata keys.
- Name-based inventory grouping (`nativeClassifyGgufTensors`) produces fixed,
  layer-dense, routed-expert, shared-expert and Engram roles; the canonical index
  carries the grouping, explicitly as inventory rather than execution policy.
- `nativeGgufShardSha256` and `nativeGgufMaterialIndexJson`: canonical material
  inventory binding each shard path/size/SHA-256, validated metadata and tensor
  entries; shards are sorted and duplicate paths rejected.
- `ndnsf-di-gguf-index SHARD...` emits the canonical inventory; `--verify INDEX`
  reopens it, rereads every shard, regenerates the inventory and rejects any
  path, digest, metadata or tensor mismatch.
- Synthetic 640-byte shard was exercised end to end, including index reopen and
  index/shard tamper rejection.
- `Experiments/prepare-deepseek-gguf-material.py` is the maintained preparation
  entry: resolves local shards, invokes the native tool for the material and role
  indexes, reopens the material index with `--verify`, writes them atomically,
  and records a receipt. It refuses existing outputs, duplicate/symlink shards,
  expected-size mismatches, and native-tool failures. Python orchestration tests:
  6/6; with `NDNSF_GGUF_TOOL` pointing at the built native tool, a synthetic
  40-layer closure shard was prepared end to end and produced 126 roles. An
  optional expected manifest now binds full-shard SHA-256 in addition to size.
- The native-tool integration test also drives truncated, bad-magic and
  missing-routed-role shards through the same preparation entry; each fails and
  leaves no output directory. With `NDNSF_GGUF_TOOL` set: 8/8 Python tests.
  Real full-shard digests await the full artifacts.
- `tests/unit-tests/deepseek-v41-gguf.t.cpp`: synthetic valid shard plus
  malformed-header/bounds/overlap/duplicate-metadata cases and the canonical
  material-index shape; registered in `tests/wscript` and
  `tests/check-profiles.json`.

## Verification

```bash
WAFLOCK=.lock-waf_linux_build ./waf --out=build build \
  --targets=ndnsf-distributed-inference,onnx-source
LD_LIBRARY_PATH=$PWD/build ./build/onnx-source --run_test=Spec273DeepSeekGguf
# 6 test cases, no errors
LD_LIBRARY_PATH=$PWD/build ./build/ndnsf-di-gguf-index /tmp/fixture.gguf > /tmp/index.json
LD_LIBRARY_PATH=$PWD/build ./build/ndnsf-di-gguf-index --verify /tmp/index.json
# {"ok":true,"shards":1}
```

## Audit hardening (2026-12-02)

- Role closure now rejects any `layer.N` role with `N >= block_count`
  (`GGUF_ROLE_LAYER_OUT_OF_RANGE`), not only missing layers.
- Tensor/metadata counts are bounded by the actual file size before reserve, so a
  tiny shard declaring a million entries fails without a large allocation.
- Unsigned metadata/layer parsing rejects leading whitespace and trailing text.
- The CLI entry moved to `NDNSF-DistributedInference/cpp/tools/` so it cannot be
  globbed into the DI shared-library adapter group.
- Python preparation rejects duplicate expected-manifest basenames and `--plan`
  no longer prints a fabricated blockCount.
- Tests: `Spec273DeepSeekGguf` 8/8; Python preparation 9/9 with
  `NDNSF_GGUF_TOOL` (2 skipped without it).

- T51 preparation: `nativeGgufRoutedExpertSlice` maps a routed expert id to the
  exact byte interval in a stacked expert tensor (validated with a synthetic
  `[256,2,4]` `IQ2_XXS` tensor and out-of-range/role negatives; 9/9 C++ cases).

- T51 cache primitive: `GgufExpertCache` keeps bounded routed-expert slices,
  counts hits/misses/evictions, and evicts only unleased entries; a synthetic
  4-expert tensor exercises lease retention and budget pressure (10/10 C++ cases).

- T51 planning primitive: `nativeGgufMoeGeometry` reads block/expert/topK/shared/
  hidden/intermediate sizes from GGUF metadata and `nativeGgufExpertRanges` emits
  contiguous EP ranges; synthetic geometry and degrees 1/2/4/8 are covered
  (11/11 C++ cases).

- T51 NDNSF boundary: `GgufLogitsRunner` translates an NDNSF `input_ids`
  TensorBundle into a backend logits call and returns an encoded `logits` bundle;
  a deterministic fake backend covers token extraction, output shape and missing
  input (12/12 C++ cases). The production llama/ggml backend is still open.

- T51 transition backend: `GgufProcessBackend` invokes the native runner with
  authenticated token ids and reads `--logits-out`; a fake-runner test covers the
  fork/exec, temp-file and float decoding path (13/13 C++ cases). Provider
  factory registration and model/context reuse are still open.

- T51 factory boundary: `registerGgufProcessBackend` exposes the transitional
  backend as `gguf-llama-process` with explicit model/runner metadata; a test
  registers it and executes the runner boundary end to end (14/14 C++ cases).
  Provider configuration and the production llama/ggml backend are still open.

- T51 three-tier supply: `GgufExpertSupply` serves NVME direct reads, `HOST`
  cache leases and an injected `DEVICE` upload, with identical bytes across tiers
  in a synthetic 4-expert test; concurrent acquisition coalesces to one read
  (24/24 C++ cases). The GPU device implementation and Provider lease wiring are
  still open.

## Remaining T50 work

- Real GGUF shard/section inventory and independent upstream GGUF tool comparison
  for selected expert blocks (offsets, type, decode).
- Role/expert/Engram material grouping and sealed manifest identity.
- Native file validation entry integration with `prepare-native-deployment.py` and
  fresh-process reopen / bad-artifact rejection.
- Actual model files are not present locally; only synthetic fixtures are verified.

## Bound role inventory and fresh-process reopening (2026-12-02)

Base `c16a2b4b`. The previous prepare path verified the material index, then
derived role material from independent shard-path reads. The role identity was
not tied to the verified inventory. The maintained native CLI now builds the
role inventory from the same verified shard indexes and binds it to the
canonical material-index digest. The paired verifier compares canonical
content and rejects changed shard bytes, role offsets and even an integer
offset replaced by a JSON float. Checked `origin/KVCache@8027f6c6` for GGUF
role/material validation. It has no corresponding implementation or test.

`scripts/build-safe.sh build --targets=ndnsf-di-gguf-index,onnx-source` passed;
`build/onnx-source --run_test='Spec273DeepSeekGguf/*'` passed 25 cases and 245
assertions. With `NDNSF_GGUF_TOOL=$PWD/build/ndnsf-di-gguf-index`, the host
preparation suite passed 13 tests, exercising the native CLI in separate
processes. `--roles` on the existing six real sparse-header inputs returned
40 layers, 126 roles and 1,043 tensors. This latter check covers header
compatibility only. Raw results are in
`results/spec273-t50-bound-role-index.IYj4bj5F/`.

The regular deployment path still needs to consume a pinned material/role
pair. It must verify against an independently configured trusted identity
and protect cold range reads. The paired verification above covers the
preparation tool, not that Provider boundary or full-payload reopen on Tiger.

## Pinned material and authenticated cold reads (2026-12-02)

Base `a972e659`. Checked `origin/KVCache@8027f6c6` for GGUF or an applicable
prepared-file reader. The older prepared model is a different format. The
maintained local cache's bounded `pread` followed by digest verification is
the relevant existing pattern. V2 generation computes the full-shard digest
and consecutive block digests together. A pinned reopen checks the canonical
index digest before opening its referenced shards and verifies each header
against that index. The cold reader hashes every touched block from one
read-only descriptor before releasing bytes. Offline `--verify` still
recomputes all payload digests and accepts v1 inventories.

`scripts/build-safe.sh build --targets=ndnsf-di-gguf-index,onnx-source` passed.
The native GGUF suite passed 26 cases and 260 assertions. The new native case
compares an unmodified cross-block read, verifies an intact block while its
neighbor is corrupt, rejects that corrupt block on first touch, and rejects
a changed manifest path before looking it up. It also exercises v1 reopening
and its ineligibility for pinned use. The Python preparation suite passed all
13 cases against the built CLI. The actual 5,780,704-byte metadata shard
matched the frozen full SHA-256 and six independently computed block digests;
the six real sparse-header role inventories remained unchanged. Logs are in
`results/spec273-t50-pinned-blocks.VyRxmZTr/`.

The installed role/profile path must still pass the independent digest into
the native reader. This round did not read all six full payloads on Tiger.

## Node-local staging under the original sealed identity (2026-12-02)

Base `48f17135`. Verified `origin/KVCache@8027f6c6` has no GGUF pinned
staging path to port. The existing index includes the original absolute
paths. Reopening the pair with an explicit staged directory now reconstructs
the original sealed documents using the headers of node-local files, with no
opening of the original paths. Only the returned consumer indexes carry the
node-local paths; digest verification on each cold read is preserved.

Waf built `ndnsf-di-gguf-index` and `onnx-source`. The native GGUF suite
exercised physical relocation, a verified cold read, symlink rejection and
same-basename collision rejection. Python tests ran the installed
`ndnsf-di-gguf-index --verify-pinned` from outside the source tree and checked
the exact staged library with `ldd`. They covered missing local file, successful
reopen after moving the original shard, wrong pinned digest and tampered roles.
All 14 preparation cases passed against both the built and staged CLI.
Commands, library resolution and results are in
`results/spec273-t50-staged-reopen.sYfQF9Ia/`.

The role/profile path of the actual Provider still needs to use this
admission result. No full-payload iTiger job was run for this change.

## Role-scoped staging (2026-12-02)

Base `c034d7d1`. The GGUF staged opener on this base required all six local
files for every role. `origin/KVCache@8027f6c6` has no corresponding GGUF
path. The staged opener now checks the same pinned full inventory and reads
only the files needed by an explicit list of material groups. The returned
indexes expose only the selected tensors. Each opened header is checked
against the sealed one, and payload blocks still use the original hash table.

Waf built `ndnsf-di-gguf-index` and `onnx-source`. The C++ suite passed
27 cases and 286 assertions, including a two-shard fixture with only one
shard staged, inaccessible out-of-scope tensors in the staged shard, and
rejections for missing required shards, unknown/duplicate groups and modified
headers. All 14 Python preparation cases passed against both the built and
isolated installed CLI, with the staged library confirmed by `ldd`. The first
native run resolved the old global SDK and failed at symbol loading. The rerun
resolved the just-built SDK and passed. Commands, library resolutions, artifact
digests and logs are in `results/spec273-t50-role-staging.n8yi94yl/`.

This closes selective reopening for the material reader. Provider role/rank
Selection must still bind the material groups. Full six-shard deployment and
real IQ4_NL row comparison are open.

## Pipeline role identities (2026-12-02)

Base `79af9ccd` and historical comparison `origin/KVCache@8027f6c6`. The
DeepSeek adapter can now generate a single-rank text PP stage's material
groups, shard basenames and artifact digest from the pinned inventory and the
same typed role structure used by Selection. The consumer recomputes the
digest before opening stage files. The two-stage fixture moves the source
shards away, checks exact embedding, layer, final output and Engram ownership,
and distinguishes a stale stage digest, a changed tensor dtype, unsupported
rank geometry and a missing required Engram shard.

Waf built `ndnsf-di-gguf-index` and `onnx-source`. With the candidate SDK,
28 C++ cases passed with 304 assertions, and all 14 Python preparation
cases passed. See `results/spec273-t50-pp-role.pserK2N5/`. The caller still
needs a GGUF catalog and runtime admission. No benchmark, product Provider
request or iTiger job was run for this change.

## Selection binding (2026-12-02)

Base `744e96c9`. The production Selection sealer and parser preserve the GGUF
material digest, compare it in the selected role and assembly, and retain
typed tensor dimensions when reopening the role JSON. The historical
`origin/KVCache@8027f6c6` already restores typed dimensions on its projection
path and has no GGUF contract. The new model-specific field is checked against
the independently pinned material in the native staging API. GGUF members
with ONNX-only recipe fields or a missing material digest are rejected. The
shared Provider preparation dispatcher refuses unsupported GGUF stages before
the ONNX assembly callback.

Waf built the index and three native test targets. `di-epoch-projection`
passed 158 cases and 4,993 assertions, including the protected GGUF plan
encode/decode fixture, wrong-assembly digest and dispatcher rejection.
`Spec273DeepSeekGguf` passed 28 cases and 305 assertions. The legacy DeepSeek
kernel ABI target passed 12 cases and 131 assertions. Python passed 14 cases.
The run also checked the file-level cut20 closure from actual GGUF headers.
Commands, digests and logs are in `results/spec273-gguf-selection.jfsXSGie/`.
Requester catalog, stage execution, installed runtime and the T52 gate are open.

## Provider material preparation (2026-12-02)

Base `b767d39c`; `origin/KVCache@8027f6c6` has no GGUF preparation branch.
Both native Provider entry points now drive the same local manifest loader
and post-Selection material preparation. Preparation matches the local model
and material digest, role backend and ABI, then verifies the scoped shard
headers and source byte ceiling. The prepared spec owns the exact role and
immutable file indexes. Handler validation compares the role again before
runner construction. Authorization and active-work boundaries remain with
the existing handler. GGUF staged indexes are opened per preparation; this
work has no shared-runner residency result.

The native artifact fixture exercised local manifest parsing, required staged
metadata, active cancellation, a foreign model pin, a source budget rejection,
and comparison of the typed spec against Selection. The independent real
six-header inventory located the only model metadata on the 5,780,704-byte
shard 1, with 40 layers and zero weight tensors. Both PP stages now select this
shard in the v2 role digest in addition to their weight closure.

`di-native-provider`, `ndnsf-di-gguf-index`, `onnx-source`, and
`di-epoch-projection` built. The GGUF suite passed 30 cases and 344 assertions,
the projection suite passed 158 cases and 4,993 assertions, and all 14 Python
material cases passed. See `results/spec273-provider-gguf-material.AeBPS9pr/`
for the exact candidate and logs. This verifies the preparation-to-factory
contract using a fixture. The real GGUF runner backend and production requester
catalog remain open, and there was no iTiger job.

## Authenticated pipeline attention dependencies (2026-12-02)

Base `2fae2b81`. `origin/KVCache@8027f6c6` contains no C++ DeepSeek GGUF
planner or equivalent regression. The native graph reader opens the unique
metadata shard against the independently pinned v2 inventory. It derives
compressed KV, index top-k and candidate dependencies from authenticated
header blocks. The Provider checks closed layer ranges before handing the
materials to the factory. The diagnostic and Provider use the same parser.

Full 1017 metadata sample: 5,780,704 bytes, SHA-256
`f356f198561f56df36f7ab92d7238a926646d76de992c34f15bcb939a5f529b9`.
The sample inventory digest was
`sha256:ac1af784cbce708d07e0349f33fbd2d0c2b1810991870d6f273d7dcb44a95fc5`.
Independent `gguf 0.18.0` parsing agreed on all 40 executing layers and the
5120-wide, four-stream hidden geometry. `[0,20)` and `[20,40)` passed;
`[24,40)` and `[37,40)` first needed compressed KV from layer 20. The
fixture also rejects a candidate dependency when KV and top-k have local writers.

The first real probe used the wrong Unicode serialization for the inventory
digest and was rejected at pinning. After using the native canonical encoding,
it reached the layout rule, which had incorrectly required exactly 40
compression ratios. Following the pinned reference loader, the parser uses the
first 40 of the 43 values and rejects arrays shorter than the decoder.
The first C++ tamper test also used the wrong expected reason string. The
rerun asserted the existing `GGUF_BLOCK_DIGEST_MISMATCH` reason.

`scripts/build-safe.sh build --targets=ndnsf-di-gguf-index,onnx-source,di-epoch-projection`
passed. `build/onnx-source --run_test='Spec273DeepSeekGguf/*'` passed 31 cases
and 362 assertions. `build/di-epoch-projection` passed 158 cases and 4,993
assertions. `tests/python/test_prepare_deepseek_gguf_material.py` passed 14 cases
in the deployment venv with the just-built CLI and shared library. Commands,
identities, the oracle and outputs are in
`results/spec273-gguf-pipeline-graph.1Ppby3K6/`.
The real sample covers the metadata layer. Production Requester role
generation, activation and epoch-state transport, full shard staging, and
end-to-end execution remain open.

## Requester admission for prepared GGUF roles (2026-12-02)

Base `21fdab8f`. The corresponding preparation code and fixtures were
checked on `origin/KVCache@8027f6c6`; they contain no GGUF admission.
`NativeRequestPreparation` admits checked file-backed DeepSeek contracts
against the pinned inventory, graph/adapter identity, candidate role
ownership and resource envelope. Prepared CUDA roles may leave the device
unbound. The placed assignment must pass the ordinary device and assembly
checks before the artifact port is called. The fixture checks wrong layer
ownership, wrong inventory, a missing CUDA assignment, the wrong manifest,
foreign artifact identity, and an attempt to turn model prefetch back on.
The checked binding preserves the prepared recipe and model manifest for the
existing Authority grant and Selection path. Authority already accepts an
exact independently configured model digest in `allowedModelManifests`.

`scripts/build-safe.sh build --targets=di-epoch-projection` succeeded.
`build/di-epoch-projection --report_level=short` passed 159 cases and 5,009
assertions, including the new 16-assertion preparation case. The GGUF Provider
regression `build/onnx-source --run_test='Spec273DeepSeekGguf/*'` passed 31
cases and 362 assertions against the updated shared library. Commands and
candidate hashes are in `results/spec273-gguf-request-admission.59vIHyF3/`.
Both tests use local fixtures. The production catalog still has to construct
the checked roles and artifact binding, and the installed Requester and
Provider have yet to complete a protected GGUF request.

## Pinned metadata to native Requester catalog (2026-12-02)

Base `78c932f0`. No corresponding GGUF catalog implementation was found under
`origin/KVCache@8027f6c6`. `NativeRequestCatalog::load` recognizes
`DEEPSEEK_V41_GGUF` and derives closed text ranges, the vocabulary from
embedding/output tensor shapes, and the activation ports. The verified index
and the one staged metadata shard suffice for role preparation. The loader
accounts for whole physical shard files in the Provider's source-byte budget.
The stable metadata name and the admitted artifact identity are bound by the
existing `NativeRequestPreparation` path.

The native catalog fixture tests a two-stage shape, distinct peer assignment,
producer namespace/session/epoch naming, original-root artifacts with no
model prefetch, and a mismatched closed cut. The same inventory under a
one-stage layout has exactly the same planning graph and legal cuts.
The six real header samples independently show 40 layers and both token
embedding and output shapes `[5120, 129280]`. These are header observations.
The fixture covers a sealed local inventory and does not requalify the
full 1017 payload inventory.

`scripts/build-safe.sh build --targets=ndnsf-di-gguf-index,onnx-source,di-epoch-projection`
succeeded. The GGUF suite passed 32 cases and 386 assertions, including 24
assertions in the new catalog case. The projection suite passed 159 cases and
5,009 assertions. The existing ONNX publisher, prepared metadata and native
planning suites passed 134 cases and 16,331 assertions. All three native sets
passed using the repository test harness's isolated directories and keychain.
The first broad selector used the wrong Boost separator and ran no tests.
The first direct compatibility run opened the default PIB, so its result was
superseded by the isolated rerun. All 14 preparation cases passed with the
just-built CLI. Logs and candidate identities are in
`results/spec273-gguf-request-catalog.dki1i0BR/`.
The installed Requester still needs the explicit Runtime local GGUF route
through `freezeConfig`, `ModelPreparationCache`, and the CLI source entry.
The stage runner and runtime state/generation contract remain open.

## Installed Requester local model preparation (2026-12-02)

Base `cd490186`. Checked the corresponding Runtime, model cache and Requester
entry points on `origin/KVCache@8027f6c6`; there is no local GGUF route to
port. `Runtime::open` freezes the explicit local catalog, then `User::prepare`
uses it directly through the existing cache owner. Stored-mode attempts are
rejected before transport setup. The cache skips model publication lookup,
ONNX source loading and inspection, and model publication. It uses no Repo
model reference and reserves no ORT preparation budget. The native fixture
asserts zero calls to all three supplied Repo ports, one cold build with a warm
cache hit, and rejection when the combined metadata files exceed the bound.

Waf built `DI_NativeRequester,ndnsf-di-gguf-index,onnx-source,di-epoch-projection,di-preparation`.
The three native sets passed in the repository's isolated harness (32 GGUF
cases/397 assertions, 159 projection cases/5,009 assertions, 43 preparation
and Runtime cases/1,199 assertions). All 14 Python material cases passed
against the staged index executable. The first staging attempt used an
unsupported wrapper mode and did not install anything. The rerun used
`scripts/build-safe.sh run -- ./waf install --targets=DI_NativeRequester,ndnsf-di-gguf-index,ndnsf-distributed-inference,ndnsf-distributed-repo,ndn-service-framework --destdir=<stage>`.

Outside the checkout, the staged `DI_NativeRequester --config requester.json
--prepare-only` prepared the same pinned three-layer fixture in 10 ms and
8 ms from two fresh processes. The NFD socket was absent and no weight shard
was present in the staged model directory. Both receipts have the same
manifest and preparation identity. A conflicting Repo configuration was
rejected before creating its directory. A one-byte metadata budget was
rejected at the material index. ELF resolution, executable and library hashes,
fixture preparation and invocation logs are in
`results/spec273-gguf-runtime.bE1dypjZ/`. This record covers local package
preparation only. The protected inference request, GGUF runner and epoch state
remain open.

## Pinned GGUF generation admission (2026-12-02)

Base `62352a0f`. The GGUF catalog, local material and generation admission
symbols have no corresponding implementation at `origin/KVCache@8027f6c6`.
The authenticated GGUF header supplies the context and EOS. The sealed
embedding and output shapes must agree on vocabulary. These facts are owned
by the catalog's prepared planning template, which the request planner
matches by its original model and splitter. The planner reuses the DeepSeek
inline token admission and preserves the separate ONNX role byte and tensor
checks. Replacing or copying the prepared cache does not retain its proof.
The GGUF fixture calls the production planner and covers the next
runtime/ACK gate for valid input, as well as EOS substitution, a token at
the vocabulary bound, context overflow and a cache without the owned proof.

Waf built `ndnsf-di-gguf-index,DI_NativeRequester,onnx-source,di-epoch-projection,di-preparation,spec272-deepseek-execution`.
The isolated GGUF, projection and preparation/Runtime suites passed 32,
159 and 43 cases (406, 5,009 and 1,199 assertions). The first projection
invocation preceded the end of its link and failed before execution.
The post-link rerun passed. Both legacy DeepSeek ONNX generation gate cases
passed (19 assertions). All 14 Python material tests passed. A pinned
read of the original 5,780,704-byte metadata shard agrees with `gguf`
0.18.0 on the context (1,048,576), EOS (1) and the 40-layer cut20 graph.
The Waf-staged Requester reopened the same pinned fixture outside the
checkout in two processes (6 ms and 9 ms), with no NFD socket. Mixed Repo
configuration and an insufficient metadata byte budget were rejected.
Exact commands, ELF resolution, installed hashes and logs are in
`results/spec273-gguf-generation.PMQZ9rAV/`. Provider execution,
recurrent state pairs and the T52 gate remain open.

## Installed per-stage file preflight (2026-12-02)

Base `fd4cf497`. The corresponding deployment source and adapter paths at
`origin/KVCache@8027f6c6` have no native GGUF role material preflight.
`ndnsf-di-gguf-index --pipeline-material REQUESTER_CONFIG` loads the
production Requester catalog under its configured source-byte limit and
emits role ranges, artifact identities, shard basenames and per-role
physical bytes. With a role and stage directory, the new process opens
that role through `nativeOpenGgufPipelineRoleMaterial`. This validates
headers and graph closure. The payload blocks are authenticated when read
by the running Provider. The native preflight opens no Repo.

Waf built the index target and installed the two-stage fixture and native
actors in an isolated prefix. The initial unrestricted install started
building unrelated test targets and was interrupted. The focused
installation passed. The MiniNDN fixture staged two files (265,440 B) for
`[0,2)` and three (266,144 B) for `[2,3)`. Distinct native subprocesses
reopened each copy with the planned digest. The final stage rejected the
first stage's directory with `GGUF_OPEN_FAILED` for `output.gguf`, and an
undeclared role reported `GGUF_PIPELINE_ROLE_UNKNOWN`.

Both native Provider manifests used their staged directory. Two local
requests returned the three expected tokens and each matched three
protected activation objects and three feedback objects. First/repeat wall
to Requester exit was 1.328/3.239 s, Requester CPU through terminal was
393.821/499.876 ms, and all ten processes exited zero without force.
Commands: `./waf build --targets=ndnsf-di-gguf-index -j2`, Waf install
with `--targets=ndnsf-di-gguf-index,gguf-stage-fixture,DI_NativeRequester,di-native-provider,DI_NativeArtifactAuthority,App_ServiceController`,
then the installed-prefix invocation in the model recipe. Artifact and
configuration identities, staging plan and run logs are under
`results/spec273-role-preflight.ByPQb8p9/network/`.

The read-only iTiger check found the six full payload files and a separate
llama.cpp shard-6 symlink. The remote source manifest matches all six
frozen LFS SHA-256 and byte-count pairs, totaling 248,834,257,920 B at
`65d53bc8be65123e255ff02f3ded958b6dbf54fd`. This check did not reread
payloads. The checked project paths had no sealed role/material indexes.
Full-file v2 sealing, managed deployment and real role reopen remain open.

## Managed deployment for pre-staged GGUF (2026-12-02)

Base `303e3e99`. No GGUF deployment path was found in the corresponding
Ops files on `origin/KVCache@8027f6c6`. For the explicit GGUF catalog,
Ops normalizes the requester to its existing native local file form
and binds the configured index pair and metadata directory. Slurm
mount projection takes the Provider's role allow-list and native service
manifest to expose only that role's staged directory and indexes. All model
mounts on this path are read-only. The native Provider still owns material
identity and admission after Selection.

`python3 -m venv`, `python -m pip install -r
tests/python/requirements-deployment.txt` and `umask 077; python -m pytest
tests/python/test_ndnsf_di_deployment_config.py` used the same isolated
interpreter. The first full suite failed six new requester cases in the
test fixture because raw Providers did not have the optional parameters
object. The corrected fixture passed all ten focused cases and the final
full suite passed **961 cases in 159.34 s**. It exercises old publication
and source-cache routes, read-only mounts for each GGUF actor, explicit
wrong model-input rejection and launch rejection if the staged role is
missing. Container mount tests use a fake Apptainer child to capture
the wrapper's arguments.

The installed wheel's `ndnsf-di cluster check` admitted a real fixture
preparation configuration outside the checkout. The production Ops renderer's
native JSON then ran through the Waf-installed `DI_NativeRequester
--prepare-only`. It returned `PREPARED` in 14 ms with the expected manifest
digest and no Repo directory. Early attempts to run this extra probe hit
the fixture's cryptography import boundary and a stale provider list on a
prepare-only input. The successful probe uses the installed fixture-support
packages and the proper managed prepare configuration. Wheel, Requester
and configuration digests and exact results are in
`results/spec273-ops-gguf.wDKylElU/`.

Managed deployment can consume pre-staged directories. The full-shard v2
sealing and verified staging inside each assigned iTiger node remain open.

## Bounded native staging and fresh reopen (2026-12-02)

Base `2b67ed42`. The corresponding DeepSeek adapter path at
`origin/KVCache@8027f6c6` has no GGUF staging implementation. The new
`ndnsf-di-gguf-index --stage-pipeline-material` uses the authenticated
Requester role and exact physical closure. The existing Provider reopen
validates the source headers and role, and `VerifiedBlockReader` checks
each copied block. Writes are bounded by the role's sealed byte count and
checked against a 2 GiB filesystem reserve by default. Only the complete
directory is published by an atomic no-replace rename. Exceptions and
cooperative SIGINT/SIGTERM cancellation release the owned temporary copy.

Waf built and installed the index tool, GGUF fixture, native actors and
`onnx-source` into `build/spec273-stage-check/usr/local`. The native suite
`Spec273DeepSeekGguf` passed 38 cases and 816 assertions, including a
cancellation after writing the first staged file. The material preparation
suite passed 14 tests using the installed index. The MiniNDN launcher now
invokes the actual stage command, compares copied files with independent
SHA-256, and reopens each role in a fresh process. Its weight shard has a
full integrity block and a short final block. It rejects a modified byte
in the final block, a destination above the disk reserve, and an existing
destination. Only the two completed role directories remained.

| Stage | Staged files | Staged bytes |
| --- | ---: | ---: |
| `[0,2)` | 2 | 1,314,016 |
| `[2,3)` | 3 | 1,314,720 |

Both Providers then served their staged copies. The first and repeat
requests took 2.484 and 2.785 s wall to Requester exit, and 448.187 and
544.580 ms of Requester CPU through terminal. Both produced all three
expected tokens and matched three protected activation objects and three
feedback objects. All ten processes exited zero naturally. This is a
functional CPU fixture, with file staging performed before both requests.
`results/spec273-verified-stage.l64UBDoq/` holds the build, install,
focused test and exact artifact/launch receipts. The local build and staging
filesystem is ext4, shared with `/tmp`. The installed-consumer prefix uses
423 MiB and remains the current reusable staging verification prefix.

The iTiger read-only check found no installed `ndnsf-di-gguf-index` under
the current project deployment tree. It launched no cluster job. Delivery
of the native tool in the deployment artifact, full v2 sealing, and
real job-local stage/reopen remain open.

## Native tool delivery in the installed SIF (2026-12-02)

Base `d47cb3ee`. No GGUF packaging path was found at
`origin/KVCache@8027f6c6`. In the maintained installed-image definition,
the Waf install and final native artifact inventory include
`ndnsf-di-gguf-index`. The host driver compares its executable metadata,
artifact SHA-256 and packed bytes, then runs the packed executable twice
to create and reopen a 32-byte GGUF fixture. The validated build record
propagates the GGUF capability to managed Slurm admission.

`bash -n` and 94 tests passed across the template, build-only driver
and build record suites. The fake Apptainer driver rejects an executable
omitted from both receipts as well as a native reopen that returns an
incorrect response. Eleven ELF fixture cases initially skipped because
`patchelf` was absent. The rerun used Ubuntu's `patchelf=0.10-2build1`
extracted under the test result directory and all 94 ran. The actual
Waf-installed host executable independently created the v2 index and
returned `{"ok":true,"shards":1}` in a new process. The isolated
deployment suite passed 962 tests in 160.47 s, including GGUF admission
with and without the capability.

Evidence: `results/spec273-sif-gguf.D7UeHLjR/` and
`results/spec273-sif-ops.6FSsCLfH/`. The local host has no Apptainer.
The packed-image native smoke, delivery, and iTiger full-file staging
still require a real build and allocation. The GGUF index can work
independently of the inference backend; the SIF's GGML execution
dependency is still a separate open boundary.

## Sealed GGML CUDA build inputs and image admission (2026-12-02)

Base `fb6eda6b`. The matching container builders on `origin/KVCache@8027f6c6`
have no GGML SDK completion. The maintained base builder now checks locked
source and compiler archives, builds only the pinned GGML libraries in the
base, and runs a native C++ link probe. The application Waf build consumes
the SDK only when its base manifest declares it. The packed Provider, DI
library and expert probe must resolve the sealed CUDA GGML backend. The
packed expert probe checks backend registration before managed Slurm may
accept the `ggufCudaSdk` receipt.

The Tiger parent receipt for `084bd666b512e7988faa91b37ae7b2089981bd1b50b9468de562f908c1c0d45b`
matches SDK SHA-256 `024d400e4885e0f9e46d5ae649d5b0d5c7dbe8c43eec6f9a739983c237588ea0`.
It seals libcudart 12.9.79 and ONNX Runtime C++ 1.31.1. This inventory lacks
the cuBLAS, cuBLASLt and NAC patch completion required for this candidate.
The build throws before compiling if the parent CUDA libraries cannot be
reopened at their sealed identities. The full image and GPU inference were
not started.

The sealed GGML build bundle reopens the pinned llama.cpp source, CUDA
12.8.93 compiler and CMake 3.31.6 from verified input files. Its architecture
list is 75, 89 and 90. The first native trial reached compiler detection and
failed because the NVIDIA redistributable laid out its libraries under `lib`
while `nvcc` searched `lib64`. The bundle now contains an internal `lib64`
link. The standalone GGML CMake entry expected a missing `ggml.pc.in`, so the
build uses the upstream root and installs the `ggml` component. An explicit
static option then failed to link shared GGML because upstream added `-static`
to the targets. The maintained build now links shared GGML against the
parent's sealed CUDA runtime. The local `sm_89` build linked the real GGML
CUDA library and executed the base probe with clean loader settings. The
installed NDNSF probe returned `GGUF_CUDA_LINK_CHECK_PASS` with that SDK and
rejected it with the CPU-only SDK. With the linked CUDA SDK and no available
device, `--cuda-moe` returned `GGUF_CUDA_EXPERT_DEVICE_UNAVAILABLE` without
creating either output. This check exercised linkage and registration.

The final focused deployment, base, template and build-record suite passed
212 cases. It used the dedicated deployment venv and the saved Ubuntu
`patchelf` test fixture. The fake Apptainer regression declares the SDK
in the base but omits linked CUDA artifacts and confirms rejection before
any installed entry starts. The source bundle, verified CUDA 12.9.1 cuBLAS
archive for the Tiger parent, commands and first failures are recorded in
`results/spec273-ggml-sif-sdk.wz1Dufmg/`.

## Tiger base recovery and build retry (2026-12-02)

The CPU preflight `315361` ran `ldd -r` in the earlier base. Its ONNX Runtime
Provider required CUDA 13 libraries, while its SDK sealed CUDA 12. The
replacement is `/home/tma1/ndnsf-di/recovery-spec272-t04/base/base-recovered.sif`,
with image SHA-256 `3c822b5a80f61d5b110143888a7c64311d8fcff62eb5763e66ea52078520213b`
and SDK manifest SHA-256 `260c6f7e7e21dc9cb7e43c7987f5989d503540a081c51363b16082677b5957cc`.
Its recovery record verifies the NAC patch. Its CUDA 12 ONNX Runtime is
paired with `libcudart.so.12.8.90`, byte-identical to the toolchain runtime.
Commit `d3962db1` permits sealing the corresponding cuBLAS and cuBLASLt pair.
Six focused checks passed, and a real-library probe verified sealing and
reuse with cuBLAS 12.8.4.1.

The job scripts, locked source/toolchain inputs and logs are under
`/project/tma1/ndnsf-di/runs/spec273-ggml-base.7oS0UoOC/`. Local commands,
parent receipts and reproductions are in `results/spec273-tiger-ggml-base.5PZpLT4Q/`.
Builds use job-local `/tmp`. The build-only application job produces a
native indexer for the material job. The material job reads the original
six model files and prepares their native v2 index and role manifest.

| Jobs | Candidate | Result or first failure boundary |
| --- | --- | --- |
| `315362` → `315363` → `315364` | `d3962db1` | Base passed parent, NAC and tokenizer checks; launching extracted CMake failed with `Permission denied`. The dependent jobs were cancelled. A local root-mapped user namespace reproduced mode `0600` on the tool. |
| `315365` → `315366` → `315367` → `315368` | `5589b491` | Base completed in 18m 50s on `itiger08`. GGML CUDA compiled and the packed SIF passed dependency checks for 4,390 artifacts. SDK SHA-256 `c8f19bc6a3359e7b1dab9cac5f898b42f7f803bdcb633676b8904ce8419647b4`. SIF SHA-256 `bb6de23586a94c8ce01fcaaf488eb38c6bd01fd8bb4c86cc5caa111948b50610` (4,969,439,232 bytes). Application job failed before handoff because the runtime archive intentionally omitted the host packer. Its dependents were cancelled. |
| `315380` → `315381` → `315382` | `5589b491`, base from `315365` | Retry supplies a separate pinned host packaging archive while preserving the runtime source seal. The local handoff, render and build-boundary validations passed with the real SDK manifest and a placeholder image. Actual job reached Waf compilation after validating the corresponding SIF and exact runtime source seal. The next jobs seal the six files, then stage and reopen `[0,20)` and `[20,40)` on job-local NVMe. |

The staging job uses the existing C++ catalog with explicit CPU and CUDA
backend ABIs. A small local GGUF preflight generated a plan, staged both
roles, and obtained byte-identical role receipts from fresh reopen processes.
The test used the corresponding fixture cut at layer 2 and did not exercise
a CUDA device. The full-file process will measure both role closures and
release each temporary copy after verifying it.

The current Tiger `source-manifest.json` matched all six names, sizes and
digests in the tracked recipe (248,834,257,920 bytes). This checks the
manifest against the recipe; job `315367` rehashes the actual source files.
All 14 host preparation tests passed with the candidate native indexer.

The host Waf build of `model-contracts,di-logits-dtype` succeeded. With the
candidate libraries first in the loader path, Qwen planning and Wan DiT /
UMT5 ONNX execution passed 4 cases (5,007 assertions), and Qwen generation
state passed 18 cases (106 assertions). The earlier host loader omitted GGML
and then selected the system DI library, which aborted in the Wan fixture.
The exact candidate loader closure and retry are in the same result
directory as the job scripts. Representative deployed dense cold/warm
timing and MoE resource counts remain open.

The isolated T51 expert diagnostic uses the packed application SIF and the
sealed 93,109,129-byte layer-7 fixture
`sha256:e9b402d4132a4447a795ff4de394e41788e3be377d5cd454d64320fa86a4ae8d`.
The prep/probe scripts, receipts, captured bytes and independent replay are in
`results/spec273-tiger-ggml-base.5PZpLT4Q/retry/retry-application/isolated-home.aO40s8AM/`.

| Job | Outcome / first failed step |
| --- | --- |
| `315380` | Waf-built and smoke-tested application SIF from `5589b491`; completed on itiger08 in 20m51s. SIF `sha256:a09fc3cfeb823a78eeae4a60b62d4411e4e5c7bd808835bb9fbccd2fb2d87f69`, build-only status. |
| `315381`, `315383` | The installed loader tried to create `/home/tma1/.ndn` during ndn-svs default KeyChain initialization. Both jobs failed before entering the native CLI; dependent staging `315382` was cancelled. |
| `315408` → `315409` | Replaced `--no-home` with a fresh job-owned writable home on the job's verified `/tmp`, preserving the image and data digests. The first job verifies the six shards and the second stages and reopens each closed role. |
| `315410`, `315411` | H100 native fixture reached CUDA. Both jobs matched expert IDs and weights, and rejected a one-byte weight budget before producing output. CPU relative L2 was at most `2.21e-7`. CUDA's two rows were `0.0201673`, `0.0202023`; original limit `2e-4`. Disabling CUDA fusion produced byte-identical outputs. Both cleanups removed job scratch. Sampled process memory peaked at 648 MiB on job 315410; this is observational, not the device workspace bound. |
| `315418` | Projection harness rejected its temporary basename before opening the SIF. Scratch was removed. |
| `315420` | Reused the maintained job-bound scratch basename. H100 (itiger01), expert 157's two original input rows, relative L2 `1.42e-7` and `1.41e-7`, max absolute `9.54e-7`, maximum managed graph bytes `50,307,200`, within the same 64 MiB cap. Scratch removed. This checks one routed triplet. A CPU feasibility check applying F32 projections to the shared expert failed the original threshold on one row, so v2 retains its proven CPU contraction. |
| `315423` → `315424` | Queued candidate application build from `0e443120` against the same qualified base, followed by the full two-row real-layer MoE probe with route, numerical, and weight/graph negative checks. |
| `315425` → `315427` | The reference build's host revision check failed because the compute node has no Git. The retry reads the exact pinned detached HEAD, verifies the source seal and uses the same CPU b11870 libraries. The startup check intentionally uses a missing model. |

The independent float64 replay used the same frozen bytes. CPU `Q8_K` matched
the CPU oracle within `6.06e-8` relative L2. Simulating CUDA `Q8_1` activation
rounding alone accounted for the gap up to `4.03e-5` residual relative L2.
Including the `IQ2_XXS` integer partial truncation reduced the residual versus
H100 to `1.01e-7`. The original threshold remains in force. T51 CUDA numerical
equivalence and the T52 static gate are open.
## Slurm Provider-owned staging (2026-12-02)

The frozen managed config can opt in with `platform.gguf_shard_source`.
The host owner checks the allocation's disk-backed `/tmp`, claims an
actor-specific directory, stages with the installed `ndnsf-di-gguf-index`,
and verifies the receipt from a separate read-only reopen process. It
starts the Provider with only the staged role visible and removes the
private directory after the process groups have drained. Finished
deployments require the release receipt. The prior caller-owned staging
mode remains supported.

The isolated installed Ops CLI checked the Slurm configuration from
`/tmp`. A host probe invoked the Waf-installed indexer through the
production staging helper's command arguments. It staged exactly 1,314,016 B
of the Stage0 fixture, reopened the two expected files, and rejected a
changed block with `GGUF_BLOCK_DIGEST_MISMATCH` without a published role
directory. The probe used the host loader rather than Apptainer.
Owner tests check the read-only Provider mount, receipt mismatch, copy
failure, cancellation and preservation of a preexisting owner. Commands,
the qualified control wheel SHA-256, native receipt and deployment logs are
under `results/spec273-managed-staging.U2jfzQ8W/`. The complete
role closures and managed real Slurm execution remain to be qualified.

The v2 application image build `315423` completed. Its
`BUILT_UNQUALIFIED` 5,013,975,040 B SIF is pinned by
`sha256:4f5338f7cdd713825d7d50aa195a949a946b8bc23094d462d83461cca0b6121f`.
The installed-v1 receipt admits the native index and the linked GGML CUDA
SDK. The complete real H100 expert job `315424` is queued for resources.
The independent CPU reference `315427` passed linking and startup to the
intentional missing-model rejection, then removed its private scratch.
No full-weight reference capture or full inference was launched.

The same installed Ops staging helper ran under real Apptainer on itiger10.
Job `315432` copied, reopened and rejected the changed block, then the
diagnostic script reported a missing schema field during final state
serialization. Its five owned process groups had already drained and the
batch trap released scratch. With the host-operation schema supplied,
`315433` completed. The verified copy and independent reopen covered
1,314,016 B in 7.196 s including the cached-image check. The allocated
mount was `/dev/nvme0n1p1[/315433/.315433/_tmp]` (XFS). The corrupt block
was rejected, five process groups drained without forcing and the job
released scratch. Exact wheel and image, inputs, native receipts and
cleanup are in `results/spec273-managed-staging.U2jfzQ8W/tiger-smoke-retry.wdJGBWaM/`. This was a staging fixture with no inference.

## Role derivation after source-manifest verification (2026-12-02)

`3ca69ebf` derives the role inventory in the reopened native process from
the pinned v2 index once the preparer has matched each computed SHA-256 to
the trusted expected manifest. The original unpinned path still opens and
hashes the sources. The role digest and staged-read contracts are unchanged.
No corresponding GGUF code was present in `origin/KVCache@8027f6c6`.

The Waf-installed native index passed all 14 preparation tests. The test
reopened the same role inventory first with source access and then with
only the pinned inventory, and rejected an altered pin at
`GGUF_INDEX_DIGEST_MISMATCH`. The independent original 1017 header scan
produced the same 126-role inventory as the earlier header scan. See
`results/spec273-pinned-role-index.WC2Q7ieD/`.

The prior in-flight six-file seal (315408) still uses the original two-pass
script. A read-only observer preserves its atomically published first-pass
v2 index if the second pass outlives the job. This observation does not
publish material or turn the dependent staging job into acceptance.

Job 315408 atomically emitted the first-pass result after reading all
248,834,257,920 source bytes. The Waf-installed `--roles-from-index INDEX PIN`
entry derived all 126 groups from that index after matching all six sizes and
file SHA-256 sums against the fixed source manifest. The canonical pin is
`sha256:cbf782436715d072fcb12752ab55662848fd0053db7a840c1d3dcd0ac8a13071`.
The two indexes and preparation receipt were copied with a SHA-256 list and
published atomically on iTiger. The obsolete second scan was stopped only
after remote verification and logged `MATERIAL_SCRATCH_REMOVED`. Job 315409
was cancelled while pending. The replacement jobs 315469 and 315470 verify
the two complete role closures and reopen on the new SIF.
