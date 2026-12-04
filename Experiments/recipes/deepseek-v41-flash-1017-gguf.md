# DeepSeek V4.1 Flash 1017 GGUF (text-only) source recipe

Frozen source for Spec 273 T50/T51/T52. Text AR only: five `IQ2_XXS` model
shards plus the `IQ4_NL` Engram table. The vision `mmproj` file is intentionally
excluded.

| field | value |
| --- | --- |
| Hugging Face model | `ISTA-DASLab/DeepSeek-V4.1-Flash-1017-GSQ-RCO-GGUF` |
| frozen revision | `65d53bc8be65123e255ff02f3ded958b6dbf54fd` |
| files | 6 GGUF shards |
| payload total | 248,834,257,920 bytes (248.83 GB, decimal) |
| Tiger target | `/project/tma1/ndnsf-di/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8` |
| extraction | `Experiments/recipes/download-deepseek-v41-flash-1017-gguf.sh <target>` |

## File identities

| file | bytes | SHA-256 (HF LFS oid) |
| --- | ---: | --- |
| `DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00001-of-00006.gguf` | 5,780,704 | `f356f198561f56df36f7ab92d7238a926646d76de992c34f15bcb939a5f529b9` |
| `...-IQ2_XXS-00002-of-00006.gguf` | 39,535,781,184 | `25af3785ccf925f54137e1ead4c481a8952315dc0b1af6519a99407f67bce8f3` |
| `...-IQ2_XXS-00003-of-00006.gguf` | 39,736,712,000 | `8168d0998fc494def2e1952d83c131425a108660aae9d29190f5a8670ab62b48` |
| `...-IQ2_XXS-00004-of-00006.gguf` | 39,036,908,384 | `9eb9b4de1968f150dfc207eb31c27be9cd9b5666a9a6246bde8a22b184b4bee0` |
| `...-IQ2_XXS-00005-of-00006.gguf` | 19,923,784,832 | `7e35f6b4e6fc46f6c4b152b593d84d683c5ece695ae6ad734f556198c041bec1` |
| `DeepSeek-V4.1-Flash-Engram-IQ4_NL.gguf` | 110,595,290,816 | `3dac4c54893ad7aa89103c0028500eadc78e74112cef3a2930a97e67dc9fb4f3` |

The download script resumes partial files, verifies each size and SHA-256 before
renaming it into `source/`, then writes `source-manifest.json` and `READY`.
It intentionally does not download model variants other than the text-only
`IQ2_XXS` + Engram pair.

## Tokenizer and reference input

For the managed text deployment, use the standalone `tokenizer.json` from
the [official 1017 source revision](https://huggingface.co/deepseek-ai/DeepSeek-V4.1-Flash-1017/tree/08c8657f02291e11b6f6b63e0e16014f8e748518).
Keep it beside the six-file GGUF source, with its own identity.

| File | SHA-256 |
| --- | --- |
| `tokenizer.json` | `c90dfa01249db1be4245780a052ede752e1361c612ac6d08e2bdada7d599476b` |
| `tokenizer_config.json` | `6ac8c8dc065ed118161d02dd532749ae3f52c243deac27872134fae2f50d8547` |

Set the deployment's `model.tokenizer` to that file and bind its digest in
the Requester generation options and oracle policy. Native Provider text
decoding admits the same digest. The original GGUF metadata and official
JSON agree on all 129,280 vocabulary positions and 127,741 ordered BPE
merges. The installed NDNSF tokenizer and pinned llama.cpp vocabulary-only
entry agreed on English, Chinese, mixed whitespace/UTF-8 and arithmetic
samples. BOS is 0, EOS is 1, and the short reference uses no implicit BOS.

The initial short text reference uses `The capital of France is`, with
the exact input IDs `[671, 6102, 294, 8760, 344]`, context 64, greedy
sampling and at most three new tokens. Use the same IDs in the Requester
input bundle and llama.cpp reference. Capture the actual output and stop
condition from both runs.

## Use

```bash
scp Experiments/recipes/download-deepseek-v41-flash-1017-gguf.sh itiger:/tmp/
ssh itiger '/tmp/download-deepseek-v41-flash-1017-gguf.sh /project/tma1/ndnsf-di/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8'
```

The target is outside Git; the recipe and identities above are the tracked input
authority. Local hosts may keep only headers/fixtures; full cold-start execution
must use the Tiger copy.

## Preparation entry input

`prepare-deepseek-gguf-material.py` takes the six real shard files (five
`IQ2_XXS` shards plus the real `DeepSeek-V4.1-Flash-Engram-IQ4_NL.gguf`), not the
`...-00006-of-00006.gguf` symlink created for llama.cpp:

```bash
python3 Experiments/prepare-deepseek-gguf-material.py \
  --native-tool /path/to/ndnsf-di-gguf-index \
  --output /project/tma1/ndnsf-di/material/iq2-xxs \
  --shard .../IQ2_XXS-00001-of-00006.gguf ... \
  --shard .../IQ2_XXS-00005-of-00006.gguf \
  --shard .../DeepSeek-V4.1-Flash-Engram-IQ4_NL.gguf \
  --expected-manifest .../source-manifest.json
```

`--expected-manifest` accepts either the downloaded `source-manifest.json`
(`files` array) or a `{file: {bytes, sha256}}` object. Symlink shards are rejected.
The native tool derives `role-materials.json` from the revalidated
`material-index.json` and binds the role inventory to its canonical digest.
With a trusted expected manifest, the preparer verifies each computed full-file
digest against that manifest and passes the resulting canonical v2 digest to the
second native process. This process derives the roles from the sealed inventory
without rereading the shard payloads. Without a manifest, role derivation still
rereads and verifies the source files. Node staging and Provider admission
verify the required headers and payload blocks in both cases.
The v2 material index stores the full-shard SHA-256 and a digest for each
1 MiB file block, including the final short block. Use the canonical material
digest recorded in the preparation receipt as an input to an independently
pinned deployment configuration. Regenerate old v1 material for range-verified
execution. The offline verifier still accepts the v1 inventory format.
From a fresh process, verify both files and the referenced shards together:

```bash
ndnsf-di-gguf-index --verify /path/material-index.json /path/role-materials.json
```

For files already staged on a node's NVMe, reuse the original indexes and test
the node-local copy with the digest pinned in deployment configuration:

```bash
ndnsf-di-gguf-index --verify-pinned /path/material-index.json /path/role-materials.json \
  "sha256:<pinned-material-digest>" /absolute/path/to/node-local-shards
```

The node-local files use the sealed shard basenames. Preflight checks the
index pair and the staged shard headers. The native range reader verifies
payload blocks when they are accessed.

For a partial staging directory, append the material role names declared by
the role inventory, such as `fixed.embedding` or `layer.0.routed_experts`.
The verifier authenticates the complete index pair and opens only the local
shards that contain the requested material roles. Native consumers receive
only the selected tensors. Run without role arguments to verify all shards.
Material roles are storage groups. The deployment's execution role must
bind the groups it needs for its layer range and state contract.

Check a proposed half-open layer range against the authenticated attention
dependencies using the staged metadata shard:

```bash
ndnsf-di-gguf-index --pipeline-graph /path/material-index.json \
  "sha256:<pinned-material-digest>" /absolute/path/to/staged-shards 20 40
```

This reads the unique metadata shard and matches its header and block digests
to the pinned inventory. It reports the text graph and rejects ranges that
would need compressed KV, index top-k or candidate selections from an earlier
stage. Activation and epoch-state transport are separate runner contracts.

To check the CPU lookup for selected Engram rows, use the v2 material index
and the independently pinned digest. The diagnostic reports decoded float32
values in the specified row order, including duplicate row IDs.

```bash
ndnsf-di-gguf-index --engram-rows /path/material-index.json \
  "sha256:<pinned-material-digest>" 0 7278 19999
```

The diagnostic verifies the backing blocks before decoding and limits decoded
output to 1 MiB. Use it with a bounded sample for numerical comparison.

Check how token IDs select those rows using the pinned index of the metadata
shard. Put any preceding tokens before `--`, in chronological order.
The output is ordered by token, n-gram order, then head.

```bash
ndnsf-di-gguf-index --engram-row-ids /path/metadata-index.json \
  "sha256:<pinned-material-digest>" 14 42 43 44 -- 45 46
```

### Provider pipeline material configuration

A local Provider service manifest can declare a GGUF role with `kind` set to
`gguf` and `backend` set to `deepseek-v41-gguf-cpu` or
`deepseek-v41-gguf-cuda`. The local Provider service plan uses `"modelFormat": "gguf"`.
The artifact row has an empty `path` and these `metadata` fields:

| Field | Value |
| --- | --- |
| `ggufMaterialIndex` | Absolute path to the v2 material index |
| `ggufRoleIndex` | Absolute path to the role inventory |
| `ggufShardDirectory` | Absolute path to the staged shards |
| `ggufMaterialIndexDigest` | Deployment-pinned inventory SHA-256 |
| `ggufModelManifestDigest` | Deployment-pinned model manifest SHA-256 |
| `ggufBackendAbi` | ABI of the deployed stage runner |
| `ggufCpuLimits` | Host execution limits as a JSON object encoded in a metadata string |
| `ggufCudaLimits` | GPU expert weight and graph limits for a CUDA role, encoded in a metadata string |

After Selection authorization the Provider matches the pins and role ABI,
recomputes the role digest, opens the selected shard headers, and checks the
stage's attention dependencies against the verified metadata. The
metadata shard is part of both stage closures and counts toward the source
byte limit. The Provider passes typed material to the runner factory.
With Waf's `--ggml-prefix` enabled, the factory registers the CPU and hybrid
CUDA stage runners. Use `ndnsf-deepseek-v41-gguf-cpu-v1` for the CPU backend
and `ndnsf-deepseek-v41-gguf-cuda-experts-v2` for the CUDA backend. The Requester
recipe's `backend_abi` supplies a common ABI for the entire layout. For a mixed
layout, use `backend_abi_by_role` with one entry per role in place of `backend_abi`.
The Provider's `ggufBackendAbi` must match its role. Supply
`context_tokens`, `threads`, `state_bytes`, `host_expert_cache_bytes`,
`expert_workspace_bytes`, `layer_workspace_bytes`, `attention_workspace_bytes`,
`index_workspace_bytes`, `compressor_workspace_bytes`, and `edge_workspace_bytes`
as unsigned integers in `ggufCpuLimits`. Set `expert_tier` to `host` for
bounded host caching or `nvme` for direct reads. The Provider owns these
limits. They constrain the authenticated role and its admitted token prefix.
For CUDA roles, supply positive unsigned byte limits `weight_bytes` and
`graph_bytes` in `ggufCudaLimits`. Their sum must fit the role's sealed device
memory requirement. Reserve additional headroom in the role's resource profile
for CUDA runtime and kernel workspace. Selection binds one `cuda:<slot>` from
the Provider's offer. Device lookup and graph execution require that device.
The hybrid ABI puts routed expert projections on CUDA. It keeps the shared
expert, attention, Engram, KV, routing, SwiGLU and weighted reduction on the
Provider's CPU.

The stage runner accepts native generation epochs and keeps its KV, compressor
fragments and token history in the Provider. It emits the four typed tensors
for an intermediate stage or logits for a final stage. Decode requires the
previous epoch's local state handle. The Requester seals one
`gguf_state_in.<layer-begin>` and `gguf_state_out.<layer-begin>` pair per role.
The wire contract declares fixed-size `uint8` ports for these handles. Actual
handles stay inside the Provider and are absent from inter-stage dependencies.
Use cached `TOKEN_STREAMING` application options and omit state-port overrides.

The Requester preparation contract uses the same pre-authorized manifest
digest as the Provider configuration. The Authority must allow that exact
digest independently. The Requester binds Selection to the pinned model
metadata Data name and each role's GGUF artifact digest. The binding disables
model prefetch and keeps key grant acquisition in the ordinary request flow.
The native Requester catalog loader accepts `splitter.kind: DEEPSEEK_V41_GGUF`.
It derives each role from the authenticated attention graph and the staged
shard inventory. Its source schema adds three absolute paths:

| Catalog field | Input |
| --- | --- |
| `source.gguf_material_index` | v2 material index |
| `source.gguf_role_index` | Derived role inventory |
| `source.gguf_metadata_directory` | Directory containing the original metadata shard basename |

Set `source.digest` to the pinned v2 inventory digest and
`source.model_manifest_digest` to the digest admitted by the Authority and
configured on the Providers. `source.data_name` is the original stable model
metadata Data name. `source.canonical_graph_digest` and `model.graph_digest`
are the SHA-256 of canonical JSON containing
`schema: ndnsf-di-deepseek41-gguf-text-graph-v1` and
`materialIndexDigest: <source.digest>`.

`splitter.roles` is the stage order, `splitter.cuts` is the list of internal
layer boundaries, and `splitter.resources_by_role` gives each role's
resource profile with exactly one concrete GGUF backend. The recipe includes
`artifact_profile_digest`, the [stage ABI fields](#provider-pipeline-material-configuration),
`quantization`, and `protection_epoch`. Use `input_format: OPAQUE` with a positive
`max_payload_bytes`. The loader derives each stage's source-byte bound
from the physical shard closure. The wire contracts carry float32 hidden
and previous FFN pre-mix plus int64 positions and token IDs at each boundary.

Get the exact per-role shard basenames and source bytes before staging.
On the assigned node, stage the role into a fresh directory under the
job's private `/tmp`, then reopen it from a new native process:

```bash
ndnsf-di-gguf-index --pipeline-material /absolute/path/to/requester.json
ndnsf-di-gguf-index --stage-pipeline-material /absolute/path/to/requester.json \
  Stage0 /project/path/to/sealed-source /tmp/job-private/Stage0
ndnsf-di-gguf-index --pipeline-material /absolute/path/to/requester.json \
  Stage0 /tmp/job-private/Stage0
```

The commands use the Requester catalog and its source limit. Staging verifies
every copied block, includes the metadata shard and limits the write to
the role's sealed physical bytes. It checks the destination filesystem's
reserve (2 GiB by default, overridable by `NDNSF_DISK_RESERVE_BYTES`), reopens
the private copy, then publishes the complete directory atomically.
The destination's canonical parent must already exist. Both staging and
reopen use the same role admission as Provider preparation. The receipt
includes the material pin, stage artifact digest, layer range and physical
shard bytes. Keep the Requester catalog's pinned inventory and metadata
paths readable. At runtime the Provider authenticates the payload blocks
it consumes.

The same authenticated header supplies `deepseek41.context_length` and
`tokenizer.ggml.eos_token_id`. The Requester checks the vocabulary against
the sealed embedding and output tensor shapes. The planner accepts inline
`input_ids` as an int64 `[1,tokens]` tensor, requires the pinned EOS token,
and checks token IDs and total requested context against those facts.
The role owns the position cursor.

Use requester source mode with the GGUF catalog. Model preparation reads
the two inventory files and the authenticated header under
`limits.max_source_bytes`. It skips model Repo lookup, fetch, export, and
publication. The ONNX assembly limit does not reserve memory on this route.
The model-specific Repo configuration and stored-model preparation modes
are rejected at the native entry.

In an `ndnsf-di-deployment-v1` configuration, put this catalog in
`requester.catalog` and omit `requester.model_input` or set only
`{"mode":"source"}`. Keep the Controller, Authority, Requester and Providers
in the managed deployment, with the existing grant and namespace bindings.
The deployment launcher renders the native local-GGUF form and does not
allocate model Repo handles. For Slurm, give both inventories and the
metadata directory absolute paths. Point `model.manifest` at the native
service manifest with the GGUF artifact row for each stage, and set each
Provider's `parameters.roles` to the role it serves. Its row's
`ggufShardDirectory` points to the ready stage directory on the assigned
node. Put only the metadata shard in the Requester directory. The container
wrapper mounts the Provider's indexes and staged shard directory read-only.

To stage inside the serving allocation, set `platform.gguf_shard_source`
to the absolute directory of sealed original shards. Set `storage.scratch_root`
under the allocation's `/tmp`. In each Provider manifest row use
`<scratch_root>/<deployment_id>/gguf-material/<actor_id>/<role>` for
`ggufShardDirectory`, and use the same two index paths as the Requester.
The Provider step checks that `/tmp` is backed by its Slurm job disk, claims
its own directory, and runs the installed indexer to stage and reopen each
role before starting the Provider. Its role receipt records the physical
mount, free bytes, duration and native verification. The source shard
directory is mounted during staging only. The step releases its private
copy after owned children exit. A failed copy or reopen prevents Provider
readiness. Deployments with externally pre-staged directories retain the
manual per-stage preflight above.

For a two-stage Slurm qualification, render the configuration inside a CPU
allocation with the installed host Ops CLI and the pinned SIF. Set
`TMPDIR`, `APPTAINER_TMPDIR` and `APPTAINER_CACHEDIR` to private directories on
the job's `/tmp` mount. Install the Ops wheel with the pinned host requirements
in `Experiments/profiles/requirements-cpu-ops-py38.txt`.

```bash
python3 Experiments/TigerCluster/jobs/spec273/prepare-gguf-pipeline.py \
  --profile /project/path/to/frozen-profile.json \
  --output /project/path/to/fresh-deployment \
  --operator /project/path/to/operator/bin/ndnsf-di
```

The profile supplies `platform`, `release` and `nodes` from the deployment
contract, `id`, `model_name`, `source_revision`, `quantization`, `cut`,
`layer_count`, `request_timeout_ms`, `no_progress_ms` and `storage_budget_bytes`.
Set `quantization` to `iq2-xxs-iq4-nl` for the 1017 text candidate. The
Requester uses this label as the quantization component of the fixed
assignment Data name. It accepts ASCII letters, digits, periods, hyphens
and equals signs. Tensor encodings still come from the authenticated GGUF
inventory.
List `Stage0` and `Stage1` in order under `stages`, each with `node`, `budget`,
and `cpu_limits`. A CUDA stage also declares its allocation `device` and
`cuda_limits`. In the 1017 cut-20 profile set Stage0's
`layer_workspace_bytes` to 167,772,160 (160 MiB). This limit covers the
full Q5_K projection, selected Engram rows and the CPU graph plan on
layers 1 and 14. In `material`, supply `index`, `inventory`, `metadata`, `pin`,
`manifest`, `manifest_digest` and `metadata_budget_bytes`. In `workload`,
supply `tokenizer`, `tokenizer_digest`, `input`, `input_digest` and
`prompt_tokens`. The `oracle` block supplies geometry and numerical tolerances
from the independent qualification policy. The renderer binds those checks to
the actual model, role digests and three required epochs. It writes the
deployment, native stage plan, oracle policy and `cluster check` receipt in
the same private output. Apply the [T52 launch gate](https://github.com/matianxing1992/NDN_Service_Framework/blob/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/docs/t52-static-gate.md)
before submitting a full-model configuration.

```bash
DI_NativeRequester --config /absolute/path/to/requester.json --prepare-only
```

Preparation validates the pinned catalog and builds the local model package.
The stage runner, request-time grant and distributed execution are qualified
separately.

For a local functional acceptance run, use the installed GGML-enabled
Requester, Provider, Controller, Authority, index tool and
`libexec/ndnsf-tests/gguf-stage-fixture` from a Waf test build. The native
fixture generates the three-layer model and analytical reference. The
launcher makes its own identities and runs the two stages on separate
MiniNDN hosts. Use a new output directory for each run.

```bash
sudo /usr/bin/python3 tests/minindn/run-spec273-gguf.py \
  --prefix /path/to/staged/usr/local --output /path/to/new-result
```

Use `--extra-library-path` if the GGML libraries live outside the loader's
configured roots. `--prepare-only` verifies the staged material and native
Requester preparation without starting the network. The full run verifies
both Providers' grants, three streamed tokens and matched protected
activation and feedback objects on two requests. It records the first
failure boundary and actor exit statuses in `result.json`.

### Routed-expert execution

Configure Waf with `--ggml-prefix=/absolute/installed/ggml` to build the
DeepSeek CPU expert evaluator and its native diagnostic. Use the pinned
llama.cpp revision below to build the GGML CPU SDK. The llama.cpp top-level
CMake build can build target `ggml` and install its `ggml` subdirectory.
The installed runtime needs the matching `libggml`, `libggml-cpu`, and
`libggml-base` shared libraries. The baseline Waf configuration leaves
this dependency disabled. For an SDK with CUDA registered at startup, build the
same pinned GGML revision with `GGML_CUDA=ON`, `GGML_BACKEND_DL=OFF`, and
`GGML_CUDA_GRAPHS=OFF`. Each expert call owns short-lived graph tensors and
buffers. The stage executes synchronous GGML graphs without CUDA graph capture.
Make the matching CUDA backend and runtime libraries available to the executable.

`GgufCpuExpert::runMoe` consumes authenticated stage materials and token
rows after the layer's FFN normalization. The text router computes
square-root softplus affinities. Bias affects expert selection. The
router weights use the original affinities and the sealed normalization
and scaling policy. The evaluator batches tokens that select the same
expert, borrows its original quantized ranges from the host cache or
verified direct read, and runs the gate/up/down GGML graph. It reduces
contributions in each row's route order and adds the independent shared
expert once. The routed and shared graphs use their corresponding sealed
SwiGLU clamps. CPU temporary buffers are charged to the workspace cap and
the routed cache budget is shared across the stage's expert shards.

`ndnsf-di-gguf-expert-probe --cpu-moe INDEX PIN LAYER INPUT OUTPUT ROUTES`
exercises the installed evaluator and writes the FP32 output and the
per-token expert IDs and weights. It checks that direct and cached reads
produce identical results. The attention, Engram, FFN normalization, epoch
state are separate stage runner responsibilities at this entry.

`ndnsf-di-gguf-expert-probe --cuda-moe INDEX PIN LAYER INPUT OUTPUT ROUTES CUDA_SLOT WEIGHT_BYTES GRAPH_BYTES`
selects a CUDA device by its index in the CUDA backend registry. The evaluator
uploads verified quantized routed weight ranges on cache misses and evicts
resident triplets in order of least recent use. Each CUDA projection expands
one matrix on device and uses FP32 accumulation with activations rounded by
the pinned CPU `Q8_K` quantizer. This avoids a second activation quantization
in the CUDA quantized matmul. Projection buffers are released between
gate, up and down. The weight and graph limits are checked separately and exclude
the CUDA runtime and backend kernel workspace. Unavailable devices, unsupported
operations and exceeded budgets produce explicit errors. The Provider uses the
same expert backend under the hybrid stage ABI. The diagnostic exercises only
the expert boundary. Deployment still requires the matching CUDA SDK in the
installed candidate and actual device qualification.

`GgufCpuDecoderLayer` wraps the MoE with the 1017 single-pass mHC and RMS
normalization. The entry takes `hidden [tokens,4,hidden]` and, after global
layer zero, the previous layer's `preMix [tokens,4]`. Its attention
callback consumes normalized token rows. The wrapper uses the current
attention pre-mix for the FFN, combines the residual streams on both
sublayer exits and returns the transformed hidden plus the current FFN
pre-mix. The stage supplies actual attention and owns KV updates and their
commit. The CPU diagnostic can check
the wrapper with recorded attention rows:

```bash
ndnsf-di-gguf-expert-probe --cpu-layer INDEX PIN LAYER HIDDEN PRE ATTENTION \
  OUT_HIDDEN OUT_PRE ATTENTION_INPUT
```

On layers with Engram, the CPU wrapper requires the current token IDs,
their starting position, and the exact preceding n-gram tail from the stage
owner. It applies Engram before building the attention mHC coefficients.
The CPU Engram workspace must cover the quantized projection and all
temporary row, projection and hidden buffers. The isolated Engram diagnostic
accepts FP32 hidden and little-endian uint32 token and history files.

```bash
ndnsf-di-gguf-expert-probe --cpu-engram INDEX PIN LAYER POSITION HIDDEN TOKENS HISTORY OUT_HIDDEN
```

`GgufCpuSwa` binds the window, head geometry, RoPE and eight attention
tensors to the pinned role. It runs the uncompressed text attention path
with FP16 KV storage and FP32 value accumulation. It returns the output
and a candidate KV tail of at most `window - 1` rows. The caller owns commit
and keeps the prior state available if the layer fails. The diagnostic
consumes successive FP32 input chunks from position zero:

```bash
ndnsf-di-gguf-expert-probe --cpu-swa INDEX PIN LAYER OUT_ATTENTION PREFILL [DECODE ...]
```

Use layer 0 or 1 for the frozen 1017 publication. Layers with compressed KV
require their own KV and index owners and are rejected by this entry.

`GgufCpuKvCompressor` computes the compressed rows at their authenticated KV
source layers. Ratio 2 combines two projected token rows with a per-channel
softmax gate. Ratio 1 emits one row per token. The index key is projected
from the normalized latent before RoPE. Both parts are rotated at the first
position of the group and packed as a single FP16 row. The result includes
the first completed row number and an uncommitted continuation. An incomplete
group retains one FP32 projection and its gate. The stage will own completed
rows and decide when to commit them alongside its other state.

```bash
ndnsf-di-gguf-expert-probe --cpu-kv-compressor INDEX PIN LAYER OUT_ROWS PREFILL [DECODE ...]
```

The diagnostic writes successive completed rows as little-endian FP16 from
position zero. Use layer 2 or 20 to exercise the two ratios on the frozen
1017 artifact.

`GgufCpuIndexer` scores the stage's FP16 index keys using the admitted index
writer's normalized input and query latents. Visibility is
`floor((position + 1) / ratio)`. It returns sorted row IDs. The candidate
writer also returns blocks ranked by their best visible row, with the newest
block always kept. Refinement checks the original candidate owner and token
range and selects rows only inside those blocks. Shared layers check their
sealed index-writer identity when resolving a selection.

```bash
ndnsf-di-gguf-expert-probe --cpu-indexer INDEX PIN LAYER BEGIN INPUT QR KV OUTPUT \
  [REFINE_LAYER REFINE_INPUT REFINE_QR]
```

`INPUT` and `QR` contain FP32 token rows. `KV` contains the completed FP16
prefix including the current chunk. Layers 20 and 24 exercise candidate
selection and refinement. This CPU implementation budgets scores for the
visible prefix of the chunk.

The compressed path in `GgufCpuSwa` computes query latents once, shares them
with the index writer, and gathers the visible window followed by the
selected compressed latents. The same sink softmax processes both sources.
It uses compressed YaRN for raw queries, raw keys and the inverse rotation
before the output projection. The caller supplies the KV source prefix and
the required candidate or shared index selection for the same chunk. The
returned window and any written index remain candidates until stage commit.
The diagnostic can exercise a layer which owns both the compressor and index:

```bash
ndnsf-di-gguf-expert-probe --cpu-compressed-attention INDEX PIN LAYER OUTPUT CHUNK [CHUNK...]
```

`GgufCpuStage` owns one sequence on a closed CPU layer range. Layer zero
reads verified embedding rows and replicates them across the four mHC
streams. Interior stages take the previous hidden and FFN pre-mix.
At each layer the stage supplies the Engram tail and runs the existing
decoder with its attention callback. A verified compressor owner appends
completed rows to its reserved prefix. Index selections stay local to the
current chunk. The final stage collapses the last FFN pre-mix, applies
the output RMS norm and projects logits.

The stage reserves compressed prefixes against `stateBytes` for the
configured `contextTokens`. The same bound includes both old and proposed
window/partial states. A failed layer, final projection or cancellation
truncates speculative appends and leaves the cursor at the previous chunk.
The Provider factory and cross-Provider epoch transport still need to bind
this stage to the protected execution plan.

## Route assessment: why not GGUF -> ONNX

Checked 2026-12-02 against maintained sources:

- ONNX Runtime **Mobius** is the maintained ONNX GenAI exporter. Its
  `deepseek_v4` module targets `deepseek-ai/DeepSeek-V4-Flash` (43 layers,
  hidden 4096), not `DeepSeek-V4.1-Flash-1017` (`deepseek_v41`, 40 layers,
  hidden 5120, Engram/Hyper-Connections/DSpark). Mobius's published V4 export
  design has a dense sliding-window fallback and explicitly says compressed
  history/indexer execution is still a follow-up; it also states that mixed
  sub-4-bit/MXFP4 expert presets are not directly representable by its current
  MatMulNBits kernels. Mobius has no `deepseek_v41` registration in the public
  0.1.0 package.
- The official model card for this GGUF says llama.cpp **b11870+** natively
  supports `deepseek41`, including the six-shard layout, and that Strata runs
  the build on one 12 GB GPU. The GGUF is therefore the maintained upstream
  inference format, not an ONNX conversion intermediary.
- Community ONNX artifacts that do exist are for dense DeepSeek-R1-distill
  models; no maintained ONNX export of a 384-expert V4.1/1017 MoE was found.

Decision: do not add a GGUF-to-ONNX conversion step. T51 should implement the
GGUF MoE runner directly (using llama.cpp's GGUF/ggml model and kernel behavior
as the reference/oracle where needed), preserving NDNSF's own role, epoch,
authorization and MoE plan ownership. The official FP8/FP4 checkpoint remains
the source for an independent reference only; any ONNX export of it would
require a new Mobius V4.1 model, which is not a smaller path.

Sources:
- <https://onnxruntime.github.io/mobius/models/deepseek_v4.html>
- <https://onnxruntime.github.io/mobius/design/deepseek-v4-flash-export.html>
- <https://onnxruntime.github.io/mobius/getting-started.html>
- <https://huggingface.co/ISTA-DASLab/DeepSeek-V4.1-Flash-1017-GSQ-RCO-GGUF>
- <https://github.com/ggml-org/llama.cpp/releases/tag/b11870>

## Reference runner (Tiger)

- llama.cpp source: `https://github.com/ggml-org/llama.cpp`,
  tag `b11870`, commit `74bca3950054eed1795f525cb9cf06bfe796492d`.
  The tag adds native `deepseek41` support including the six-shard layout,
  Hyper-Connections, Engram and the V4.1 graph.
- Tiger checkout: `/project/tma1/ndnsf-di/third_party/llama.cpp-b11870`.
- Build: CMake 3.31.6 mounted from
  `/project/tma1/ndnsf-di/third_party/cmake`, inside the existing Ubuntu 20.04
  candidate SIF (`sif/candidate-spec272-76dac743-seal92a80508.sif`), CPU-only,
  UI disabled, target `llama-cli`. Binary:
  `build-cpu/bin/llama-cli` (version `0.7.0-dev`, GNU 9.4.0, x86_64).
- This binary is for an independent reference/oracle run on the same GGUF; it
  does not replace the NDNSF MoE runner or its role/epoch/authorization
  ownership.

## Acquisition receipt (Tiger)

2026-12-02. Target:
`/project/tma1/ndnsf-di/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8`.

- `source/` contains the six real payload files listed above (248,834,257,920
  bytes total).
- `source-manifest.json` records exactly six files, their sizes and SHA-256; all
  six hashes equal the frozen HF LFS oids in this recipe.
- `READY` exists. The downloader verified every file's size and SHA-256 before
  renaming it into `source/`.
- The llama.cpp shard-6 link was created after the download:
  `...-IQ2_XXS-00006-of-00006.gguf -> DeepSeek-V4.1-Flash-Engram-IQ4_NL.gguf`.
- Log: `<target>/download.log`; project usage remained far below the 1 TB quota.

## CPU reference smoke (Tiger, 2026-12-02)

Slurm job `315120`, node `itiger08`, 16 CPUs, 300G request, 00:21:17 elapsed,
exit 0, MaxRSS 135,334,208 KiB (~129 GiB; the 248 GB shards are mapped/evicted,
not all resident). Built `llama-cli` b11870 CPU, six-shard model, `-ngl 0`,
prompt `Hello`, one generated token:

```
model      : .../DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00001-of-00006.gguf
ftype      : IQ2_XXS - 2.0625 bpw
modalities : text
[Start thinking]
We
[ Prompt: 12.3 t/s | Generation: 0.0 t/s ]
```

The loader accepted the five backbone shards plus the Engram shard-6 link and
executed prefill. This is a working independent GGUF reference, not an NDNSF
runner and not a T51 acceptance result. Generation rate is not qualified: the
run generated one token and the terminal reports 0.0 t/s for generation.

## Native runner prototype (T51 start)

`NDNSF-DistributedInference/cpp/tools/ndnsf-di-gguf-runner.cpp` is a standalone
native GGUF runner using llama.cpp's C API: load the six-shard model, tokenize a
prompt, decode greedily through the real `deepseek41` graph and emit generated
tokens/text. It is deliberately not yet a Provider adapter; role, epoch,
authorization, result publication and expert lease ownership remain NDNSF work.

It compiled on Tiger against the local b11870 build (`ggml/include` plus
`include`, shared libraries in `build-cpu/bin`). Its model smoke job was submitted
but was still pending on Slurm priority when that paragraph was written; it later
completed as job 315151 (see the native runner smoke section); the earlier
`llama-cli` run is the verified reference for the same weights.

## Runner token/logits mode

The standalone runner now accepts `--tokens 1,2,3` and `--logits-out FILE`,
where `--logits-out` writes the final prompt token's float logits at prefill.
The separate reference capture mode uses the pinned `b11870` CPU build and
explicit token IDs:

```bash
ndnsf-di-gguf-runner -m "$first_shard" --tokens "$input_token_ids" -n 3 -c 64 \
  --oracle-directory "$new_output_directory" --oracle-cut 20 \
  --oracle-model-digest "$manifest_digest" --oracle-source-revision "$model_revision"
```

The caller verifies the shard manifest before starting the runner and passes
its digest and frozen model revision. The runner uses greedy sampling, the
GGUF EOS ID, and no implicit BOS. Each `epoch-N.json` uses the typed v3 oracle
format for the full last-token logits, sampled token, `h.20`, and
`pre_mix.20` from the preceding layer's FFN projection. Separate epoch files
preserve the actual token dimension in prefill and decode. `complete.json`
records the exact prompt, generated IDs, context and EOS after all observed
epochs are written. The same capture writes `layers/epoch-N.json` with the
actual top-six expert IDs, scaled route weights and shared expert contribution
at each of the 40 layers. For Engram at layers 1 and 14 it also records the
gather row IDs, dequantized rows and gated output. IDs retain their exact
`int32` values and other tensors use token-major `float32` arrays. The pinned
CPU scheduler fixture exercises strided route IDs, actual gather inputs,
prefill and two decode epochs, and rejects an incomplete layer set.
Full-model captures and comparisons remain open.

After the T52 gate, use the managed reference launcher inside a CPU Slurm
allocation. Pass the same `oracle-policy.json` as the comparator and the build
receipt from the pinned CPU reference. Allocate RAM for the 248.84 GB model
and its work buffers, and time for staging before inference.

```bash
python3 Experiments/TigerCluster/jobs/spec273/run-gguf-reference.py \
  --policy "$deployment/oracle-policy.json" --model "$model_root" \
  --reference-build "$reference_build_receipt" --apptainer "$apptainer" \
  --output "$fresh_reference_output"
```

The launcher verifies the native executable and its recorded SIF and libraries.
It checks the independent model manifest against the policy and streams each
original file once from project storage into the job's private NVMe, hashing
the bytes it copies. It creates the sixth-shard link inside the owned staging
directory and mounts the staged model read-only for the C++ process. The
exported `oracle/` is the comparator input. `reference.json` binds the model,
policy and binary identities, separates staging from execution time and records
scratch cleanup. A short or failed capture cannot yield this success receipt.

For a deployed GGUF candidate, enable `capture-complete-kv-state` and
`capture-logits-output` in the existing Provider diagnostics. Use
`h.20,pre_mix.20` on the ingress stage and `logits` on the terminal stage
for cut 20. The existing statistics path owns the private `.kv-complete`
directory. A GGUF observation is written after the role publishes its cut
or token feedback and commits the epoch. The record carries the model,
artifact, tokenizer and execution lineage. A bounded worker-local observation
preserves the actual expert routes, shared output and Engram tensors before
reuse of their buffers. They are written as `record.gguf.layerTensors` with the
same committed epoch record. The ingress record names the
published Data object. The terminal record identifies the admitted Data
object and contains the sampled token and final logit row. Keep capture
enabled during numerical qualification and use a separate capture-disabled
run for performance.

Keep the Provider statistics file enabled for the performance run. With
deployment timing enabled, the `gguf-stage` work span is reported per
epoch. The request's work counters include each layer's host tensor-slice
and device expert-triplet hits and misses, host-to-device and
device-to-host payload bytes, and the managed GPU weight and graph buffer
peaks. The routed-weight file-payload counter measures slices delivered by
verified file reads. It excludes neighboring integrity-block bytes, page
cache effects and non-expert weights. Record physical NVMe I/O and total
device memory separately at the allocation.

Run the installed native comparator on the exported artifacts:

```bash
ndnsf-di-gguf-compare "$policy" "$reference_directory" "$ingress_capture" \
  "$terminal_capture" "$requester_final" "$request_id"
```

Freeze the `ndnsf-di-gguf-pp-oracle-v1` policy before the runs. It records
`modelDigest`, `sourceRevision`, `tokenizerDigest`, two ordered `participants`
with `provider` and `artifactDigest`, `layerCount`, `cut`, `hiddenSize`,
`vocabularySize`, `promptTokens`, `context`, `eosToken`, `maxNewTokens`,
`logitsAbsoluteTolerance`, and `stateAbsoluteTolerance`. Set `minNewTokens`
and `maxNewTokens` to 3 for T52 to require one prefill and two decode epochs.
An earlier EOS fails this workload's coverage. The 40-layer policy
also requires `layerOracle` with `expertCount`, `topK`, `engramLayers`,
`engramHeads`, `engramHeadWidth`, `engramRowCount`, and absolute tolerances
`routeWeightAbsoluteTolerance`, `sharedExpertAbsoluteTolerance`,
`engramRowsAbsoluteTolerance` and `engramOutputAbsoluteTolerance`.
The 1017 geometry is fixed to 384 experts, 6 selected, Engram layers 1 and 14,
24 rows of width 256 per token, and a table of 768,022,850 rows. Compare each cold or
warm request by its exact authenticated request ID. The tool checks every
labelled epoch, recomputes the logical prefix from the frozen token transcript,
and matches the ingress Data name to terminal admission before comparing
the typed tensors. With `layerOracle`, every layer must come from the role
that owns it, with complete shapes, exact ordered IDs and all continuous
values within the frozen tolerances. T52 still needs the full-weight captures
and resource measurements from the installed deployment.

## Service-manifest shape for the transitional backend

A service manifest artifact can select the registered backend without changing
the assembled ONNX path:

```json
{
  "role": "/Role/GGUF",
  "kind": "PIPELINE_RANGE",
  "backend": "gguf-llama-process",
  "path": "/path/model-00001-of-00006.gguf",
  "metadata": {
    "gguf_runner": "/path/ndnsf-di-gguf-runner",
    "gguf_model": "/path/model-00001-of-00006.gguf",
    "gguf_threads": "8",
    "token_input": "input_ids",
    "logits_output": "logits"
  }
}
```

This is parsed by `nativeModelRunnerSpecsForServiceManifestFromJson`; Provider
role/profile selection for this artifact is still open.

## Persistent serve backend

The runner's `--serve` mode (stdin token lines, stdout `uint32 count + float32`
logits) is wrapped by `GgufServeBackend`. A fake server test covers two requests
over one child process, so the NDNSF boundary can keep the model/context alive
instead of reloading per request. The real model serve job has not been run;
only the standalone one-token runner job 315151 has completed.

## Native runner smoke (Tiger, 2026-12-02)

Slurm `315151` on **`itiger01`** completed with exit 0 after 00:20:17 and
`MaxRSS=135,345,228 KiB`. Verified from Tiger with
`sacct -j 315151 --format=JobID,NodeList,AllocTRES,State,ExitCode,Elapsed`:
`NodeList=itiger01`, `AllocTRES=cpu=16,mem=140G,node=1`; the submitted
`ndnsf-gguf-runner-smoke.sbatch` invokes the standalone binary with
`-ngl 0 -t 16 -c 64`. Log:
`/project/tma1/ndnsf-di/ndnsf-gguf-runner-315151.log`; a reproducible receipt with
the sacct lines, sbatch command and log SHA-256 is in
[the source branch receipt](https://github.com/matianxing1992/NDN_Service_Framework/blob/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/docs/t51-runner-smoke-receipt.md). Output:

```
{"text":"\n","tokens":[201],"promptTokens":1}
```

This is the standalone `ndnsf-di-gguf-runner` prototype against the real
six-shard model, CPU-only (`-ngl 0`). It proves the native runner can load and
execute the frozen GGUF; it is not yet an NDNSF Provider result, and generation
quality/rate are not qualified by this one-token run.

## Serve-mode smoke (Tiger, 2026-12-02)

Slurm `315186` on `itiger01` completed exit 0 in `00:00:31` (model page cache was
warm; MaxRSS 1,087,836 KiB). The runner loaded the real six-shard GGUF in
`--serve` mode, accepted token line `1`, and wrote one binary logits response:

```
output bytes: 517124
count: 129280
first logits: -4.900907 -1.0346713 -1.2535169
```

`517124 = 4 + 129280 * 4`, so the response is a complete count plus float32
vector. Raw evidence:
[t51-runner-serve-smoke](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-runner-serve-smoke).
This validates the serve transport, not an NDNSF Provider execution or T52.

### Two-request serve smoke

Slurm `315193` on `itiger01` completed exit 0 in `00:00:15` (warm page cache).
One process received two token lines and returned:

```
output bytes: 1034248
count1: 129280
count2: 129280
```

`1034248 = 2 * (4 + 129280 * 4)`, so both requests produced complete responses
from the same loaded model. Raw evidence:
[t51-runner-serve2-smoke](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-runner-serve2-smoke).

### NDNSF serve-backend probe

Slurm `315205` on `itiger01` completed exit 0 in `00:00:16`. The probe constructs
`GgufServeBackend`, which spawns the runner in `--serve` mode and sends token
`1`; it printed:

```
count 129280 first -4.900907 -1.034671 -1.253517
```

The values match the direct serve smoke within printed precision. This is the
first real-model execution through the NDNSF GGUF backend boundary. Raw
evidence: [t51-ndnsf-serve-probe](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-ndnsf-serve-probe); probe
source: `NDNSF-DistributedInference/cpp/tools/ndnsf-di-gguf-serve-probe.cpp`.
It is not a Provider role/profile run and not T52.

A follow-up probe (`315206`) sent two requests through the same backend
instance:

```
first count 129280 first -4.900907 -1.034671 -1.253517
second count 129280 first -4.980574 0.617263 -2.073534
```

Both vectors are complete and differ with the input. Evidence:
[t51-ndnsf-serve2-probe](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-ndnsf-serve2-probe).

### NDNSF runner-boundary probe

Job `315208` completed exit 0 in `00:00:24`. In addition to the two backend
requests, the probe fed a real `input_ids` int64 TensorBundle through
`GgufLogitsRunner::run` and decoded the returned `logits` bundle:

```
runner count 129280 first -4.900907 -1.034671 -1.253517
```

This validates the real-model boundary from NDNSF `RoleExecutionContext` input
to TensorBundle logits output. Evidence:
[t51-ndnsf-runner-boundary](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-ndnsf-runner-boundary). It remains a
probe, not Provider role/profile selection or T52.

### NDNSF provider-factory probe

Job `315214` completed exit 0 in `00:00:29`. The probe registered
`gguf-llama-serve` through `registerGgufServeBackend`, created the runner from a
real `NativeModelRunnerSpec`, and executed a real `input_ids` bundle:

```
factory count 129280 first -4.900907 -1.034671 -1.253517
```

This matches the direct backend and `GgufLogitsRunner` values. It validates the
maintained factory boundary, not Provider role/profile selection or T52.
Evidence: [t51-ndnsf-factory-probe](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-ndnsf-factory-probe).

### Real expert-cache probe

Job `315217` completed on itiger10. `GgufExpertCache` read expert 0 and expert 383
from real shard 2:

```
expert 0 bytes 2580480 first 128 misses 1 hits 0 resident 2580480
expert 383 bytes 2580480 first 5 misses 1 hits 0 resident 2580480
```

Both slices match the header-derived 2,580,480-byte stride. Evidence:
[t51-expert-cache](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-expert-cache); probe source:
`NDNSF-DistributedInference/cpp/tools/ndnsf-di-gguf-expert-probe.cpp`. This is
file/expert supply evidence, not a runner or T52.

### Real expert-cache hit

Job `315218` (itiger10) acquired each expert twice in one process:

```
expert 0 bytes 2580480 first 128 repeat 128 misses 1 hits 1 resident 2580480
expert 383 bytes 2580480 first 5 repeat 5 misses 1 hits 1 resident 2580480
```

The second acquisition is a real cache hit with identical bytes; evidence:
[t51-expert-cache-hit](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-expert-cache-hit).

### Real three-tier expert supply

Job `315225` (itiger10) exercised all three tiers on real shard 2:

```
tiers nvme 2580480 host 2580480 device 2580480 uploads 1 equal 1
```

NVME and HOST bytes are real; DEVICE is an injected fake upload returning the
same bytes. Evidence: [t51-expert-supply](https://github.com/matianxing1992/NDN_Service_Framework/tree/4be4d502c67f4e35306d14c87e4193c306b56d03/Experiments/TigerCluster/evidence/t51-expert-supply).
This validates the tier boundary, not a GPU kernel or T52.
