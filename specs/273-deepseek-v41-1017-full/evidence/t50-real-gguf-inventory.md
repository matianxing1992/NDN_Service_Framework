# T50 · Real 1017 GGUF shard inventory and independent oracle

2026-12-01. Source `spec273@d8fe257a`. Model:
`ISTA-DASLab/DeepSeek-V4.1-Flash-1017-GSQ-RCO-GGUF`, revision `main`, 6 shards.

## Artifact identities

| shard | bytes | LFS SHA-256 |
| --- | ---: | --- |
| IQ2_XXS-00001 | 5,780,704 | f356f198561f56df36f7ab92d7238a926646d76de992c34f15bcb939a5f529b9 |
| IQ2_XXS-00002 | 39,535,781,184 | 25af3785ccf925f54137e1ead4c481a8952315dc0b1af6519a99407f67bce8f3 |
| IQ2_XXS-00003 | 39,736,712,000 | 8168d0998fc494def2e1952d83c131425a108660aae9d29190f5a8670ab62b48 |
| IQ2_XXS-00004 | 39,036,908,384 | 9eb9b4de1968f150dfc207eb31c27be9cd9b5666a9a6246bde8a22b184b4bee0 |
| IQ2_XXS-00005 | 19,923,784,832 | 7e35f6b4e6fc46f6c4b152b593d84d683c5ece695ae6ad734f556198c041bec1 |
| Engram-IQ4_NL | 110,595,290,816 | 3dac4c54893ad7aa89103c0028500eadc78e74112cef3a2930a97e67dc9fb4f3 |

The first shard was downloaded in full and its SHA-256 matched the LFS oid. For
the large shards only the first 64 MiB (the complete header/tensor-info region)
was range-downloaded; the sparse file was extended to the declared size so the
header parser could validate absolute bounds without holding the payload.

## Native parser result

| shard | tensors | dataOffset | tensor bytes max end | covers file |
| --- | ---: | ---: | ---: | --- |
| 00001 | 0 | 5,780,704 | — | metadata-only |
| 00002 | 330 | 20,544 | 39,535,760,640 | yes |
| 00003 | 296 | 18,752 | 39,736,693,248 | yes |
| 00004 | 281 | 17,760 | 39,036,890,624 | yes |
| 00005 | 135 | 8,576 | 19,923,776,236 | end padding |
| Engram | 1 | 416 | 110,595,290,400 | yes |

Total 1,043 tensors, matching header metadata `split.tensors.count=1043`.
Metadata-only shard 00001 has 77 metadata fields and zero tensors; all shards
report `split.count=6`, with `split.no` 0–5.

Header type distribution (all shards): `F32` 168, `Q5_K` 78, `IQ1_M` 29,
`Q8_0` 26, `BF16` 22, `IQ2_XXS` 7, `Q4_K`, `F16`, `I8` etc. per shard.

## Independent oracle

`gguf` Python package **0.18.0** independently parsed the same headers. For every
one of the 1,043 tensors, name, type id, shape, relative offset and byte length
match the native parser with **0 mismatches** across all six shards. This checks
the parser's magic/version, metadata skip, alignment, tensor-info and block-size
mapping against a maintained upstream implementation.

## Commands

```bash
# header ranges (example shard 2)
curl -L -r 0-67108863 \
  https://huggingface.co/ISTA-DASLab/DeepSeek-V4.1-Flash-1017-GSQ-RCO-GGUF/resolve/main/DeepSeek-V4.1-Flash-1017-GSQ-RCO-IQ2_XXS-00002-of-00006.gguf \
  -o shard2-head.bin
cp shard2-head.bin shard2.gguf && truncate -s 39535781184 shard2.gguf
LD_LIBRARY_PATH=$PWD/build /tmp/gguf-probe shard2.gguf
PYTHONPATH=/tmp/gguf-venv /tmp/gguf-venv/bin/python compare_gguf.py
```

## Still open for T50

- Full-shard SHA-256 and data-section digest binding for the large shards (only
  declared sizes and header bytes were inspected).
- Role closure against the frozen tensor names and per-role sealing; the current
  classifier is inventory-only.
- Deployment preparation integration and a real bad-artifact/reopen run on all
  six shards.
- Full 1017 data is not retained locally; the headers are evidence only.

## Selected real block oracle

Tensor `blk.7.ffn_down_exps.weight` in `IQ2_XXS-00002` is type `IQ2_XXS`,
shape `[2304, 5120, 384]`, relative offset `22,798,457,088`; with
`dataOffset=20,544` its first block is at absolute byte `22,798,477,632` and is
66 bytes. A 66-byte HTTP range fetch produced:

```
sha256 = e45ae5f1ff1b36a3dc48b04aa2f781d24746e839b1ff5200a96aa6ca02d6e6a0
first bytes = a50d5b503b471b06e897bd15b0efb12a...
```

`nativeReadGgufTensorRange` returned exactly those bytes. Upstream `gguf`
0.18.0 dequantized the same 66-byte `IQ2_XXS` block (256 values); first values:

```
[-0.00654578, -0.00654578, 0.03518358, -0.00654578,
 -0.00654578, 0.02045557, 0.02045557, 0.00654578]
```

This covers one real selected expert block's identity, type, offset, range read
and upstream decode.

## Real cross-shard role closure

`ndnsf-di-gguf-index --roles` over the six real headers produced:

```
schema=ndnsf-di-gguf-role-materials-v1  blockCount=40  roles=126  shards=6
fixed: embedding, output, final_norm, engram
engram layers: layer.1.engram, layer.14.engram
```

All 40 decoder layers have dense, routed-expert and shared-expert roles; no
tensor is unclassified. This closes the role-closure inventory for the real
header set. Remaining T50 work is sealing the full-shard data digests, wiring the
native tool into deployment preparation, and the deployment-level bad-artifact /
fresh-process reopen run; full-shard data hashes still require downloading or a
compute-node staging run.

## Routed expert slice mapping (T51 primitive)

Real shard 2 tensor `blk.0.ffn_gate_exps.weight` has shape `[5120, 2304, 384]`
(type IQ1_M for this layer) and 384 routed experts. `nativeGgufRoutedExpertSlice`
maps:

```
expert 0   of 384: absolute offset 1,999,706,432, bytes 2,580,480
expert 383 of 384: absolute offset 2,988,030,272, bytes 2,580,480
```

The stride is exactly `dataBytes / 384`; out-of-range and non-expert tensors are
rejected. This is the interval primitive for T51's expert supply/cache path; it
has not yet been connected to a runner or a device cache.

## MoE geometry and expert ranges

From the real metadata shard (`IQ2_XXS-00001`):

```
blocks=40 experts=384 topK=6 shared=1 hidden=5120 inter=2304
degree 8 ranges: 0-48 48-96 96-144 144-192 192-240 240-288 288-336 336-384
```

The geometry is read only from GGUF scalar metadata; the expert ranges are
contiguous and cover exactly 384 experts. This is the T51 planning input, not a
runner.

## Cut20 graph and staging inventory (2026-12-02)

The full metadata-only shard matches its declared LFS SHA-256. `gguf` 0.18.0
read 40 layers and KV owners `2,8,14,20`, index owners
`2,8,14,20,24,28,32,36`, candidate source `20`, and Engram layers `1,14`.
Both compressed branches keep their owner in the same stage at cut20. At the
stage boundary the reference also carries the mHC hidden streams and prior
FFN pre-mix. The GGUF role tensor inventory omits metadata-only shard 1. A
stage builder needs the frozen model metadata before it can instantiate the
graph. The pinned reference graph is
[llama.cpp b11870](https://raw.githubusercontent.com/ggml-org/llama.cpp/74bca3950054eed1795f525cb9cf06bfe796492d/src/models/deepseek41.cpp#L699).

| Stage | Required weight shards | Owned tensor bytes | Staged file bytes |
| --- | --- | ---: | ---: |
| `[0,20)` | 2, 3, Engram | 176,991,328,256 | 189,867,784,000 |
| `[20,40)` | 2, 3, 4, 5 | 71,837,081,312 | 138,233,186,400 |

The output tensor is in shard 2 and cut20 divides the tensors in shard 3.
Whole-file staging on separate nodes duplicates 79,272,493,184 bytes across
those two shards. Weight file totals derive from the six verified headers and
file lengths. They exclude the metadata shard, state, workspace and runtime
memory. Local notes are in `results/spec273-gguf-selection.jfsXSGie/`.

## IQ4_NL Engram row comparison (2026-12-02)

Base `04738c3f`, historical comparison `origin/KVCache@8027f6c6` (no GGUF
Engram row reader). A bounded fixture adjusted only the original tensor header
row count to 20,000 and copied 2,880,000 original quantized bytes. The oracle
read the requested intervals independently from the unmodified source prefix.
The isolated Waf-installed `ndnsf-di-gguf-index --engram-rows` checked the
fixture's v2 index and decoded rows `[19999, 0, 7278, 2, 0, 12000, 1]`.
Row 7278 crosses a 1 MiB integrity boundary. Against `gguf` 0.18.0, all 1,792
float32 elements agreed bit for bit. Max absolute error was zero. Out-of-range
row and modified payload cases exited with their specific errors, with no
output rows. The changed fixture byte was restored and its original digest
rechecked.

`Spec273DeepSeekGguf` passed 29 cases and 318 assertions, including cancellation,
finite-scale checks, budget rejection and cross-block corruption. All 14 Python
preparation cases passed. Exact installed artifact hashes, loader resolution,
fixture identity and comparison results are in
`results/spec273-engram-rows.VGMDhQy8/`. This checks component behavior using
real quantized bytes. The full 110.6 GB file and the production request path
remain open for runtime acceptance.

## Engram token-to-row comparison (2026-12-02)

Base `023c3e95` with no corresponding GGUF path in
`origin/KVCache@8027f6c6`. The Waf-installed index tool used the complete
5,780,704-byte original metadata shard, whose SHA-256 matched the pinned LFS
identity. The diagnostic verified the v2 block digests and read the actual
typed token map, offsets, bucket sizes and layer multipliers. A separate
oracle used `gguf` 0.18.0 to read the original bytes and computed each order
with independent integer arithmetic following the
[reference hash](https://raw.githubusercontent.com/ggml-org/llama.cpp/74bca3950054eed1795f525cb9cf06bfe796492d/src/models/deepseek41.cpp#L218).

All 432 row IDs matched for 9 tokens, Engram layers 1 and 14, and 24 heads
per token across all orders. Partitioning the tokens into chunks of 4, 2 and
3 produced the same IDs with the preceding three tokens. The inferred shape
`[256, 768022850]` matched the original table header. Out-of-range tokens and
a one-byte change inside the token map caused typed rejections and no output
IDs. C++ passed 30 cases and 331 assertions, Python passed 14 preparation
cases. Commands, original verification, oracle, digests and results are in
`results/spec273-engram-index.ROHVS4mE/`. The source facts and row addressing
are verified components. The complete table and Provider layer execution
remain outside this run.

## CPU routed-expert numerical comparison (2026-12-02)

Base `16ea2cab`. No corresponding GGUF or GGML implementation exists
at `origin/KVCache@8027f6c6`. The local Waf profile explicitly enabled the
GGML CPU SDK built and staged from llama.cpp
`74bca3950054eed1795f525cb9cf06bfe796492d`. The upstream standalone GGML
configure failed because its expected `ggml.pc.in` was absent from this
llama.cpp tree. The unmodified llama.cpp root build of target `ggml`
and subdirectory install passed. The first Waf configure omitted the
existing ORT pkg-config directory; rerun with the installed ORT prefix
passed. No global installation or external source edits were made.

The Waf-installed native probe ran outside the checkout with the staged DI,
GGML CPU and GGML base libraries. Six bounded HTTP ranges at the frozen
revision contained three full expert-0 matrices for each of original layers
7 and 17. The ranges use different shards and cover `IQ1_M`, `IQ2_XXS`
and `IQ2_XS`. The diagnostic used a newly sealed two-layer numerical
fixture containing those unchanged quantized blocks and the original clamp
values. It compared direct reads, first host-cache acquisition and warm
host-cache acquisition bit for bit. The CPU graph borrows the immutable
cache leases and uses the GGML quantized matmuls and SwiGLU. An independent
oracle uses Python gguf 0.18.0 weight dequantization, independent Q8_K
activation quantization, FP64 matrix products and the clamped activation
formula. Each layer consumed two frozen input rows and compared all 10,240
outputs. The predeclared bounds were relative L2 < 2e-4 and elementwise
rtol 2e-4 / atol 1e-3.

| Original layer | Worst relative L2 | Worst absolute error |
| --- | ---: | ---: |
| 7 | 1.66e-7 | 1.59e-5 |
| 17 | 1.37e-7 | 1.39e-5 |

The isolated native suite passed 33 cases / 484 assertions, including
cancellation inside a compute graph, subsequent reuse, role and expert
bounds, workspace rejection and cold corruption rejection. Projection
passed 159 cases / 5,009 assertions and Python material passed 14 cases.
The initial unit invocation failed at its synthetic shard's version field,
then passed after the fixture used GGUF v3. The first real metadata
diagnostic lacked the staged GGML loader paths and performed no reads; the
rerun compared all 40 clamp values and graph ownership against the original
authenticated metadata, including both cut20 ranges and the known rejected
cuts. Source ranges, manifests, commands, digests, loader results and
oracle logs are in `results/spec273-gguf-cpu-expert.HAFr0m4P/`.
Router selection, shared expert, GPU and protected epoch execution remain
open, as does full-shard verification.

## CPU MoE block numerical comparison (2026-12-02)

Base `1a706917`. The corresponding GGUF CPU router and evaluator symbols do
not exist at `origin/KVCache@8027f6c6`. The same pinned GGML CPU SDK and
Waf profile built the final installed probe. `runMoe` consumes rows at the FFN
norm output and evaluates the text router, then batches routed rows for
each expert. It keeps the original rank order for reduction and adds the
independent shared expert once. The typed model metadata pins the
sqrt-softplus policy, normalization, scale, one shared expert, and the
separate routed and shared SwiGLU clamps. The C++ implementation checks
cancellation during routing, I/O, GGML graph execution and reduction.

The independent oracle derived the routes for two frozen rows using the
original layer 7 BF16 router and text bias. It selected six experts on each
row and eight distinct experts in total. The numerical fixture used 29
range copies from the frozen GGUF: the entire router, the text bias, the
three unmodified Q5_K shared matrices and all three matrices for each of the
eight selected routes. It preserves the original router geometry and routed
expert IDs. The sparse fixture has no original payload for unselected
experts. Native installation and execution outside the checkout used the
existing pinned v2 reader and exact staged GGML CPU/base libraries.

The output matched all 12 expert assignments and weights exactly against
gguf 0.18.0 dequantization and an independently implemented FP64 oracle
with Q8_K activation rounding. The 10,240 output elements had relative
L2 errors [1.915e-7, 2.203e-7] and worst absolute error 1.193e-6,
within the frozen relative L2 < 2e-4 and elementwise atol 1e-3 / rtol
2e-4 bounds. Direct, cache-populating and hot-cache runs gave bit-identical
results. The stage also passed the previous real single-expert probe for
layers 7 and 17. The native GGUF suite passed 33 cases and 557 assertions,
including the separate shared clamp, route binding, cancellation and
reuse, and corruption rejection. Projection passed 159 cases / 5,009
assertions and Python material passed 14 cases.

Receipt: `results/spec273-gguf-moe.5H1hALeZ/`, with pinned revision, selected
regions, hashes, install identity, loader resolution and oracle commands.
This validates the CPU MoE layer at its FFN-norm boundary. The full decoder
stage, protected epoch pipeline, GPU equivalence and T52 static gate
remain open.

## CPU layer boundary comparison (2026-12-02)

Base `2075a3bb`. The corresponding GGUF mHC boundary implementation was not
present at `origin/KVCache@8027f6c6`. The installed Waf diagnostic opens
the pinned local GGUF and runs both mHC mixing blocks, attention and FFN RMS
normalization, and the existing full CPU MoE. It returns exactly the hidden
and FFN pre-mix that the next text layer consumes. Layer zero begins at
stream zero. Later layers must supply the previous FFN pre-mix.

The stand-alone fixture uses the real layer 7 mHC and norm weights, router,
shared expert, and the routed ranges selected independently for the two
frozen synthetic token rows. It rebases that one layer to range [1,2) so
the incoming pre-mix must be supplied. Attention output is a fixed synthetic
input to the wrapper; the normalized attention input is compared separately.
The fixture preserves the 384-expert shape and has sparse holes for original
unselected expert payloads. The independent NumPy oracle implements both
mHC mixes, the source/destination Sinkhorn axes and RMS normalization, then
uses the earlier independent IQ/Q5 dequantization and Q8_K rounding. The
three checked boundaries were:

| Tensor | Compared values | Relative L2 | Maximum absolute error |
| --- | ---: | ---: | ---: |
| Normalized attention input | 10,240 | 5.382e-8 | 7.451e-9 |
| FFN pre-mix for next layer | 8 | 1.236e-8 | 1.491e-8 |
| Hidden for next layer | 40,960 | 1.105e-7 | 9.537e-7 |

Elementwise atol/rtol limits were 1e-5/5e-5, 1e-6/5e-5, and 1e-3/2e-4
respectively, with relative-L2 limits equal to the corresponding rtol.
The installed diagnostic also rejected a missing previous pre-mix for the
nonzero layer before writing any output. The C++ fixture verified the
stream-zero start, FFN pre-mix handoff, wrong pre-mix rejection, and
wrong attention result shape. All 33 GGUF cases (598 assertions), 159
projection cases (5,009 assertions) and 14 Python material cases passed. The first attempt to fetch sub-kilobyte
ranges stopped at the HTTP redirect because its body exceeded the
response cap. The bounded retry allowed that redirect body and still
required exact final Content-Range and final byte lengths.

Results are in `results/spec273-gguf-mhc.ZYxUWXiQ/`, including source range
identities, fixture and input pins, installer and oracle logs, and shared
library hashes. Real attention and its KV state, Engram integration, GPU
equivalence and the protected multi-stage request remain outside this
verification.

## CPU Engram layer comparison (2026-12-02)

Base `9d24f6e7`. The corresponding GGUF Engram runtime was absent on
`origin/KVCache@8027f6c6`. The Waf-staged CPU implementation binds the
authenticated metadata, IQ4_NL table, Q5_K projection and F32 gate to the
same local role material. It applies Engram before either mHC input is
formed. For a chunk at position P, the CPU boundary checks that the owner
supplies min(P, n-gram size minus one) previous tokens, in chronological
order. The same GGML CPU plan and cancellation owner used for expert
calculation execute the quantized projection. A failure leaves the input
vector and token history untouched.

Layer 1 at frozen revision `65d53bc8be65123e255ff02f3ded958b6dbf54fd`
used the full original KV and gate tensors and the 96 original table rows
selected by [42,43,44,92]. The installed index independently reopened the
original authenticated metadata and matched all 96 original row IDs.
For the numerical run a compact local table remapped just those
96 selected rows without changing their packed bytes. The original
token map, n-gram multipliers, widths and matrix payload were preserved.
The independent oracle uses Python gguf 0.18.0, Q8_K rounding in NumPy,
FP64 projection and a separate calculation of the four RMS-normalized
gates and value residual.

| Check | Floats | Relative L2 | Max absolute error |
| --- | ---: | ---: | ---: |
| Complete four-token call vs reference | 81,920 | 1.637e-7 | 1.491e-6 |
| Added Engram contribution vs reference | 81,920 | 2.812e-7 | 1.491e-6 |
| Prefill(3) + decode(1) vs complete | 81,920 | 0 | 0 |
| Two chunks of two vs complete | 81,920 | 0 | 0 |

Predeclared limits were relative L2 < 2e-4 and elementwise atol 1e-4 /
rtol 2e-4. No output was created when the decode chunk lacked its preceding
tokens. The C++ fixture independently exercises the decoder-layer
connection, checks that changing history changes the output, and checks that
applying Engram before the wrapper produces the same hidden and pre-mix
as the integrated path. The isolated GGUF suite passed 33 cases / 609
assertions, projection passed 159 cases / 5,009 assertions and Python
material passed 14 cases.

Results are in `results/spec273-gguf-engram-layer.SorxOnnr/`, including source
ranges, compact index and token IDs, install hashes and comparison logs.
Full-table I/O, the second Engram layer, actual attention, cross-epoch token
history ownership and real GPU inference are outside this result.

## CPU sliding-window attention comparison (2026-12-02)

Base `aacae642`. `origin/KVCache@8027f6c6` has no DeepSeek GGUF attention
implementation. The Waf-staged diagnostic used the original metadata shard
and eight original layer 0 attention tensors (90,496,256 payload bytes)
from revision `65d53bc8be65123e255ff02f3ded958b6dbf54fd`. The independent
Python gguf 0.18.0 and NumPy reference decodes the packed weights, models
Q8_0/Q8_K input rounding and evaluates RMS, RoPE, sink softmax and grouped
projection separately. KV rows are stored as FP16. The first comparison
with GGML's homogeneous FP16 K/V returned relative L2 0.004204 and failed
the 0.002 limit. The CPU vector kernel rounds each partial V sum to FP16.
Keeping FP16 cache storage and giving the graph FP32 values corrected the
accumulation path without changing the comparison criteria.

| Installed layer 0 check | Floats | Relative L2 | Max absolute error |
| --- | ---: | ---: | ---: |
| Six tokens vs independent reference | 30,720 | 8.733e-4 | 2.728e-3 |
| `4+1+1` vs six-token call | 30,720 | 0 | 0 |
| `127+1+2` vs 130-token call | 665,600 | — | 3.877e-5 |

The 130-token run crossed the original 128-row window and retained 127 rows.
The bounded C++ fixture independently checked causal order, eviction, both
output groups, sinks, missing or mismatched state, insufficient workspace,
cancel and bad block digest. The CPU path rejected a real compressed layer
before writing output. The isolated GGUF suite passed 34 cases (765
assertions), the projection suite passed 159 (5,009 assertions) and the
Python material preparation suite passed all 14 cases with the installed
index tool.

`results/spec273-gguf-swa.pAvZTdo5/` records the pinned source ranges, input
and binaries, initial failed comparison, final comparison and install logs.
The product target uses the optional GGML SDK at `74bca395`; test targets
which compile their own baseline DI closure exclude the optional sources.
This result covers layer 0 attention with explicit candidate state. Compressed
attention, stage-wide commit, protected epochs, CUDA and T52 remain open.

## CPU compressed KV producer comparison (2026-12-02)

Base `11ca2d2a`. The GGUF KV compressor has no counterpart on
`origin/KVCache@8027f6c6`. The fixture used the original metadata shard
and nine original BF16/F32 tensors from source layers 2 and 20
(15,995,904 payload bytes, revision `65d53bc8be65123e255ff02f3ded958b6dbf54fd`).
It ran the installed CPU graph on seven normalized hidden rows generated
with seed 273220, both as one chunk and as `1+2+1+3`. The independent
Python gguf 0.18.0 and NumPy oracle models BF16 activation conversion,
FP64 matrix multiplication, channelwise softmax, RMS normalization,
group-start YaRN RoPE and FP16 row packing. It compares the latent and
index-key ports separately for both invocation shapes.

| Layer | Ratio | Output rows | KV relative L2 range | Index relative L2 |
| --- | ---: | ---: | ---: | ---: |
| 2 | 2 | 3 | 3.526e-7–1.058e-6 | 0 |
| 20 | 1 | 7 | 2.483e-6–2.488e-6 | 6.743e-5 |

Both shapes pass the original oracle limits (relative L2 < 1e-3 and
elementwise atol 1.5e-3 / rtol 3e-3). An additional strict bitwise probe
failed on layer 2. At each layer, one KV value differs by one FP16 ULP
between the shapes. The maximum chunk-to-batch difference is 1.526e-5.
The synthetic C++ test checks incomplete pair withholding, completion
across chunk boundaries, exact row numbering, owner and cursor rejection,
and retry after cancellation. The installed diagnostic rejects a non-owner
before opening an output file. The native GGUF suite passed 35 cases (788
assertions), plan projection passed 159 cases (5,009 assertions), and
material preparation passed all 14 cases with the installed index tool.

`results/spec273-gguf-compressor.9AooTYYM/` records the input and install
hashes, the initial bitwise failure, and the accepted oracle comparisons.
The source-layer primitive returns a delta and candidate state. Index
selection, attention consumption and stage-local commit remain T51 work.

## CPU compressed index selection comparison (2026-12-02)

Base `92642960`. `origin/KVCache@8027f6c6` has no matching GGUF indexer.
The installed probe used the original metadata and six BF16 query/head
projection tensors from layers 2, 20 and 24 (32,440,320 bytes, revision
`65d53bc8be65123e255ff02f3ded958b6dbf54fd`). A NumPy oracle independently
computes BF16 input rounding, projection, YaRN, weighted ReLU similarities,
causal visibility and block/row rankings. The short ratio-2 case uses the
three actual compressor outputs from the installed layer-2 check. The
ratio-1 case uses generated query latents and 16,416 deterministic FP16
history rows (seed 273024). The latter exercises the real 2,048-block limit
and 512-row limit. It uses the same compressed KV owner for layers 20 and 24.

| Check | Queries | IDs compared | Mismatches |
| --- | ---: | ---: | ---: |
| Layer 2 causal rows | 7 | 12 | 0 |
| Layer 20 candidate blocks | 4 | 8,192 | 0 |
| Layer 20 selected rows | 4 | 2,048 | 0 |
| Layer 24 selected rows within those blocks | 4 | 2,048 | 0 |

Splitting the four long-history queries into `2+1+1` and supplying each
chunk's corresponding prefix preserves every ID. The native fixture checks
a tie at the row cutoff, newest-block priority, a partial block and future-row
exclusion, shared-index owner, and a refinement whose unrestricted winner
falls outside its candidate blocks. The installed probe checks the empty
first ratio-2 selection and rejects a truncated prefix before writing output.
The query latent is supplied to the component in these tests. Its stage
producer and consumption of the selected rows in attention remain open.
Native GGUF passed 36 cases (804 assertions), plan projection passed 159
cases (5,009 assertions) and material preparation passed 14 cases.

`results/spec273-gguf-indexer.68BldQa7/` records the source ranges, fixture
pin, independent comparisons, staged executable hashes and regression logs.

## CPU compressed attention composition (2026-12-02)

Base `89be0d04`. The corresponding DeepSeek GGUF path is absent from
`origin/KVCache@8027f6c6`. The installed C++ path composes the authenticated
ratio-2 compressor, indexer, window, and grouped attention for layer 2.
The fixture includes 111,929,088 bytes of original attention, compressor and
index weight tensors at revision `65d53bc8be65123e255ff02f3ded958b6dbf54fd`.
The seven inputs are the same frozen rows from the compressor check.
The independent NumPy oracle uses the previous independently computed
compressed latents and the separate Q8_0/Q8_K activation, YaRN, FP16
cache, sink softmax and grouped projection calculations. At each query,
the fixture has at most three compressed rows, below the pinned model's
512-row cutoff. The native fixture separately exercises a two-row cutoff.

| Run | Floats | Relative L2 | Max absolute error |
| --- | ---: | ---: | ---: |
| Seven tokens, one call | 35,840 | 1.0643e-3 | 2.6962e-3 |
| `1+2+1+3` split | 35,840 | 1.0663e-3 | 2.6962e-3 |

The two runs pass the existing attention comparison limits (relative L2
< 2e-3 and elementwise atol 6e-3 / rtol 5e-3). The maximum difference
between invocation shapes is 7.313e-4. The native fixture checks the shared
consumer, no completed group at the first token, top-k exclusion, exact
softmax inclusion of window and compressed rows with sinks, and rejection
of missing or non-finite selected rows. The retained input state does not
advance on failure. An offline check of all 40 text layers in the original
shard headers found Q8_0 for Q-A/KV, Q5_K for Q-B/output and F32 for norms
and sinks, all supported by the adapter. This check covers header geometry,
while the numerical run covers layer 2.
Native GGUF passed 37 cases (828 assertions), projection passed 159 cases
(5,009 assertions) and material preparation passed 14 cases.

`results/spec273-gguf-compressed-attn.m5tZkZcR/` holds the provenance,
oracle, staged executable hashes and isolated checks. Segment composition
with FFN, protected execution and device qualification remain open.

## Local CPU stage composition (2026-12-02)

Base `01b9fa98`. `origin/KVCache@8027f6c6` has no corresponding DeepSeek
GGUF stage. Waf built and staged a native fixture exercising
`GgufCpuStage` with a three-layer synthetic model and a shared ratio-2
compressed/index owner. The fixture ran from token embedding to logits
and independently checked the analytical nine logit values. Results were
identical through a closed `[0,2) → [2,3)` cut and across single-token
chunks. A deliberately damaged output-weight shard caused a digest error
after the layers ran. Restoring the shard and retrying the same cursor
matched the uninterrupted run, including the previously pending compressor
group. A replay at the old cursor and an insufficient state-byte cap were
rejected. The installed C++ fixture passed 34 assertions in an isolated
working directory outside the checkout. It exercises the real stage code
with small F32 tensors. It does not provide full-model or network evidence.
Native GGUF passed 38 cases (862 assertions), projection passed 159 cases
(5,009 assertions) and material preparation passed all 14 cases.

`results/spec273-gguf-cpu-stage.y80LxYBn/` records the Waf build, isolated
test and installed artifact hashes. Provider binding, protected stage
state transfer and full quantized logits on the target remain open.

## Provider CPU stage runner (2026-12-02)

Base `05a315fc`. `origin/KVCache@8027f6c6` has no corresponding GGUF
stage runner. The Waf-installed `onnx-source` test exercised the maintained
factory on the same three-layer fixture with a prefill and two decode calls.
It checked the two stages' encoded boundary tensors and logits, rejection of
a changed predecessor handle and repeated epoch, rollback if output
preparation throws, request-local state release, and exclusion of the live
runner from the cross-request cache. The fixture supplies the authenticated
context directly at the native runner boundary.

`Spec273DeepSeekGguf/*` passed 38 cases and 906 assertions. The build-tree
`di-epoch-projection` runner passed 159 cases and 5,009 assertions using the
staged shared library. The deployment virtual environment passed 14 material
tests against the staged `ndnsf-di-gguf-index`. The initial verification
script incorrectly expected the projection executable to be installed and
assumed that the Provider accepted `--help`. The corrected check uses the
Waf build output for projection and checks the installed Provider's actual
missing-plan rejection. See `results/spec273-gguf-cpu-runner.ZZd6qC7n/` for
the build and installation logs, loader paths, exact artifact hashes and
checks. The protected coordinator, MiniNDN traffic and CUDA remain unqualified.

## GGUF state contract and epoch loop (2026-12-02)

Base `1b67155f`. `origin/KVCache@8027f6c6` has no corresponding GGUF
role contract. Per-role assembly and artifact digests now bind a fixed-size
opaque state pair alongside the ordinary model ports. The catalog test
checks the names, pair ordering and typed role wire round-trip. Application
options cannot override the state map, and Provider admission checks its
local pair in the authenticated Selection. The preparation test omits the
descriptive service plan format and exercises the sealed assembly binding.

The existing three-layer CPU fixture ran through two real
`NativeProviderRuntime` and `NativeEpochCoordinator` instances using the
in-memory `CancellableBusDependencyIo` fixture. The first run computed prefill
then stalled at decode when the ingress runner saw the coordinator's Boolean
feedback marker as an extra model input. The retry validates and consumes that
marker only on the exact feedback edge. The installed fixture checked all
three epochs' logits against its analytical result, all three token events,
the final token list, stop propagation and release of both local state handles.
The fixture supplies the admission context and does not exercise Core grant,
NFD transport or physical device execution.

Waf built Requester, Provider, index and test targets and staged the
installable outputs. Installed GGUF passed 38 cases and 959 assertions.
The projection suite passed 159 cases and 5,009 assertions while loading
the staged library. The dedicated Python environment passed 14 material
cases with the staged index tool. Build retries, the failed epoch trace,
installed artifact hashes and check logs are under
`results/spec273-gguf-state-contract.PSu3fpb4/`.

## Installed MiniNDN CPU pipeline (2026-12-02)

Base `c32b9309`. The inspected projection code at `origin/KVCache@8027f6c6`
also expanded a dependency into one endpoint per tensor. This GGUF path
requires a single authenticated object for the four carried values. The
final test build includes the shared three-layer fixture producer and
installed C++ Requester, Providers, Controller, Authority and index tool.
The fixture uses F32 computation and zero-contribution IQ4_NL Engram rows.
The local native test compares each epoch's logits with the analytical
fixture outputs. MiniNDN checks the signed grant, every returned token and
the matching protected Data publications and fetches.

Topology: 1 Gbit/s and 0.25 ms per router link, two distinct Provider
namespaces, disabled NFD content store, no model Repo configured.
`--prepare-only` regenerated and reopened the index with the native tool.
The first request and the repeat used the same running actors and frozen
input and sampling. File preparation and verification preceded both trials.

| Trial | Requester wall to exit | Requester CPU through terminal | Activation / feedback | Output |
| --- | ---: | ---: | --- | --- |
| First | 1.277 s | 437.706 ms | 3 / 3 matched protected objects | 3 events, `[0,0,0]` |
| Repeat | 1.327 s | 459.515 ms | 3 / 3 matched protected objects | 3 events, `[0,0,0]` |

The initial material test found the fixture lacked the required Engram
table. The first network attempt reached Selection and rejected the
fixture trust registry's model-family binding. The next attempt verified
grants and transferred the prefill data but failed receiver lineage
admission. The projection had emitted four copies of the same stage bundle
under one dependency scope. The final candidate emitted one protected
object per stage handoff. All native processes and four NFDs exited 0
without forced cleanup, and both Providers reported complete drains.

Command: `sudo /usr/bin/python3 tests/minindn/run-spec273-gguf.py --prefix
<staged-prefix> --output <new-run-dir> --extra-library-path <installed-ggml-lib>`.
The run records commands and first failure logs in
`results/spec273-gguf-minindn.7HYRZbh3/`, with the final artifact/configuration
digests and matched counts in `network4/result.json`. This is a functional
CPU smoke. Full model numerical and CUDA qualification remain open.

The same candidate passed 38 GGUF C++ cases (813 assertions), 159 native
projection and admission cases (5,009 assertions), and 14 material preparation
tests. The corresponding logs are `final-gguf.log`, `final-projection.log`
and `final-python-material.log` in the same result directory.

## Installed expert backend boundary (2026-12-02)

Base `6f9014d7`. The corresponding adapter tree on
`origin/KVCache@8027f6c6` contains no GGUF expert backend. The Waf build used
GGML from llama.cpp `74bca3950054eed1795f525cb9cf06bfe796492d` with CPU support.
The first configure missed the ONNX Runtime pkg-config entry. Retrying with
`PKG_CONFIG_PATH=/opt/onnxruntime-1.26.0/lib/pkgconfig` reached the configured
build and isolated install under `build/spec273-stage-check/usr/local`.

The initial native run rejected a zero host-cache capacity in the test
fixture. With a valid host-cache capacity, 38 installed GGUF cases and 830
assertions passed. The real GGML CPU backend agreed with the direct CPU
expert and the analytical F32 oracle. The case checked low weight and graph
budgets, reuse of a resident authenticated triplet, least-recently-used eviction,
and rejection of a corrupted cold reread. The installed `--cuda-moe` invocation
reported `GGUF_CUDA_EXPERT_DEVICE_UNAVAILABLE` and wrote no outputs. The initial
projection selector matched zero cases. The corrected installed selector
`NativeV3*,NativeGeneration*,NativeFixed*,Spec233AutomaticSelection` passed
39 cases and 566 assertions.

The installed CPU MiniNDN pipeline used the prior topology and short three-token
workload. First and repeat Requester wall times were 1.581 s and 1.832 s, with
488.703 ms and 431.276 ms of Requester CPU through the terminal event. Each
round matched three protected activation objects and three protected feedback
objects. Every actor exited zero naturally. The retry rebuilt the test fixture
without changing the production library used by MiniNDN. Commands, candidate
digests, and results are in `results/spec273-gguf-expert-backend.eiPzCM2i/`.

This receipt covers the installed CPU path and the device graph boundary.
CUDA Provider stage construction, the actual CUDA SDK and device path,
kernel workspace accounting, and dense model end-to-end regression remain open.

## Hybrid Provider admission and local epoch check (2026-12-02)

Base `8f2cd9ce`, with no corresponding GGUF stage adapter at
`origin/KVCache@8027f6c6`. The Requester sealed a mixed CPU/CUDA role map.
Provider preparation reopened the pinned CUDA role and propagated the selected
slot and local budget. Factory checks rejected a missing slot or limit, an
over-budget allocation request, and a slot absent from the installed SDK.
Readiness checks independently rejected a mismatched slot or ONNX backend.
An actual GGML CPU backend traversed the same stage and expert graph path
over prefill and decode and returned identical logits to the direct CPU stage,
which was checked against the analytical fixture oracle.

`scripts/build-safe.sh build --targets=<runtime and C++ checks>` and Waf install
produced the isolated candidate in `build/spec273-stage-check/usr/local`.
The first build was replaced with the standard job count. The intermediate
candidate passed 38 GGUF cases and the CPU network check. The final candidate
also checks Provider manifest limit propagation and preserves existing runner
kind values. Installed tests passed 38 GGUF cases (863 assertions), 39
projection and admission cases (566 assertions), and four Qwen planning cases
(345 assertions). The Qwen cases qualify planning only.

The final `tests/minindn/run-spec273-gguf.py` run used the same small three-token
CPU workload, 1 Gbit/s, and 0.25 ms per router link. First and repeat Requester
wall times were 1.578 s and 2.484 s. Requester CPU through the terminal event
was 452.992 ms and 430.976 ms. Both rounds matched three protected activations
and three protected feedback objects. All actors exited zero naturally.
The installed library hash matches `network-final/result.json`. Commands,
measurement boundaries and artifact/configuration digests are under
`results/spec273-gguf-hybrid-provider.pYYbKNei/`.

The device SDK, CUDA kernel execution and peak memory are unqualified. The
current sealed SIF recipe still needs the CUDA GGML dependency and native
installed entry-point checks. T52 full inference remains behind the static gate.

## Committed GGUF candidate observations (2026-12-02)

The ordinary Provider epoch coordinator now sends an opt-in diagnostic after
role publication and decode-state commit. It reuses the private Provider
capture writer for the actual cut tensors, last logit row and sampled token.
The installed fixture checks the ingress publication name against the same
protected object fetched by the egress. Both roles' records bind their
model, tokenizer and tensor values to the same admitted request lineage.

The first MiniNDN run completed both requests and clean actor shutdown. Its
qualification failed at ingress capture because the observer matched a
model-local bundle name against a group-qualified publication scope. The
retry resolves the actual Selection edge and checks the publication receipt.
Both requests then passed, each with prefill, two decode epochs, three
protected activations and three feedback objects. All ten processes exited
naturally. Requester wall times with diagnostics were 2.486 s and 1.730 s.
These times include the capture-enabled execution and do not qualify a
performance baseline.

Evidence is under `results/spec273-candidate-oracle.liJJ0NjI/`. The passing
run used DI library SHA-256
`d132942658a9fff45c11788d54d51c382877ba6a65d13127d9016612e892a909`
and Provider SHA-256
`e18b3aacc39cb0702bd2c799ca3fd50b3c5e4e8bafd551b719828fbbb9b4bf28`.
The native coordinator suite passed 67 cases and 2,885 assertions, including
the new observation checks for normal commit, cancelled or failed epochs,
and a throwing diagnostic sink. The existing ONNX resident-state probe also
passed (613 assertions). Full-weight candidate/reference matching,
routing, and Engram observations are still open.

The installed `ndnsf-di-gguf-compare` now joins both Provider records and the
Requester result to the independent typed oracle. It checks the sampled
token, shape, dtype, model and artifact identities, recomputes each logical
prefix, and requires the published cut Data name to match the terminal
role's admitted name. The existing MiniNDN regression independently checks
the same names against publication and fetch logs. Both requests passed at
three epochs each. Deleting a decode epoch, changing its admitted Data name,
and changing its first logit each produced the expected rejection. The
passing candidate, policy and both trials are in
`results/spec273-oracle-compare.ry9yXMx0/minindn-negative-checks/`. The native
comparator SHA-256 is
`f9a041fdc0ff00fa56027ed5bf5b6b18b492a4099d573cd8f5e64bb7987df106`.
The reference inputs in this receipt are analytical fixture values.

### Per-layer reference and committed Provider comparison

`5b012c9a`: the pinned b11870 CPU scheduler exercised 126 typed tensors on
prefill and two decode epochs, including strided route IDs and Engram indices
from the actual gather. Missing layer 39 stopped the epoch before either output
file was created. Results: `results/spec273-layer-reference.Uu6yGdVr/`.

`6217429a`: local Waf install produced the Provider, Requester and native
comparator. The installed CPU MiniNDN entry point checked all reference layer
tensors, cut states, protected Data names, tokens, logits and lineage in two
requests of three epochs each. At decode epoch 1 it rejected a missing shared
expert tensor and reordered expert IDs, alongside the existing negative
cases. All ten processes exited naturally (no forced stops). The two Requester
wall times were 1.879 s and 2.582 s, with 304.376 ms and 410.441 ms CPU through
the terminal event. Both used the existing 1 Gbit/s and 0.25 ms per-link fixture.
Results: `results/spec273-committed-layers.BDkF2kEg/minindn-layer-negatives/`.
The DI library and native comparator SHA-256 were
`a43a2232d8cb7f2ccf532adf27d127a629404ca287d359376acef3bc2db71255` and
`43d48e4c34d777fda957db3609df91a954f2e3d2359a84a479c0570cfabb5c85`.
The installed GGUF suite also passed 38 cases and 863 assertions. The
independent reference's 1017 real-weight capture, final installed candidate,
and real protected PP results remain open.

### ABI v2, installed actor resolution and Wan regression

Source `0e443120`. The revised production routed branch preserves pinned
`Q8_K` activation rounding, keeps verified compressed weights resident, and
expands one matrix per device projection under its graph budget. Shared
expert, SwiGLU and reduction use CPU. The full real layer-7 MoE fixture,
with the CPU GGML device injected into the backend seam of the actual adapter,
matched the independent reference (relative L2 `4.28e-7` and `4.19e-7`).
This proves adapter composition on the check host. The rebuilt SIF device check
is a separate active gate. The installed CPU suite passed 38 cases and 863
assertions, the coordinator suite passed 67 cases and 2885 assertions, and
the installed GGUF CPU MiniNDN cold/warm checks passed three epochs each.

`9c2d8b4c` changes the managed Controller, Requester, Authority and Provider
loader search to resolve staged release libraries before the configured
prefix. All four exact installed ELFs resolved the sealed Core under the
staging tree. Provider also resolved the DI library there.
The initial Wan run fixture setup was missing the installed trust tool and
was repaired by installing that maintained target. The next boot produced
valid clips, but the deployment oracle had no ORT-call samples because
`--timing` was absent. The matched with-timing PP runs used the existing
Wan fixture and native cluster launcher. The whole-operation wall times
were 23.65 s and 15.07 s. The C++ deployment oracle checked the nine child
requests, actual ORT execution, role placement, trajectory and
pixels for each run. Both launchers returned normal cleanup.
Artifact, commands, result logs and operation source identities:
`results/spec273-q8k-abi.OSKlGj5p/`. This is a local dense fixture, not
GPU or real-checkpoint qualification. Matched dense performance across
candidate versions remains to be qualified.

The same local installed candidate completed the four-layer Qwen hybrid
fixture on three Providers. Both turns produced 32 tokens, and the independent
unsplit CPU model verified the generation and checkpoint progression. The
exact conversation comparator checked 599,808 Provider KV values and 4,352
logit values, with maximum absolute errors `7.153e-7` and `1.049e-5`
respectively. All six observed terminal runner records used
`onnxruntime-cpu`. The Requester process took 14.308 s and the full
operation 27.04 s. All 15 actors and forwarders stopped without forcing.
The initial release ledger had incorrectly prefixed installer SHA-256 values
and the next boot rejected a conversation journal under `/tmp`; the successful
boot used the installer ledger format and a durable ext4 journal. Exact Core
for the fixture's Repo executable was bound read-only in a disposable local
mount namespace. The installed Provider and DI SHA-256 were
`1d391dfb91b72032f5413f9938d9ed3d4a9e1f25c74cac373da12fa311f192bd` and
`386ab90681b81339b3e42f5fc995cf75f82b78838ac693853bef5d1efc279c1d`.
The result and oracle are in `results/spec273-q8k-abi.OSKlGj5p/`.

### Installed H100 MoE and native stage work statistics

Job `315424` ran the original layer-7 two-row fixture on one allocated
H100 80 GB GPU with the installed `315423` image pinned at
`sha256:4f5338f7cdd713825d7d50aa195a949a946b8bc23094d462d83461cca0b6121f`.
CPU and GPU route records were byte-identical. CUDA relative L2 against
the independent reference was `[1.90e-7, 2.10e-7]` and maximum absolute
error was `1.1921e-6`. The 100 ms sampler observed a peak GPU process
allocation of 584 MiB. The device probe exercised both budget rejections
without outputs and recorded scratch release.

Source `56834a2f` emits per-layer expert cache counts, routed payload
read bytes, host/device payload transfers and managed buffer high-water
marks into existing Provider statistics. The new `gguf-stage` scope
uses the actual epoch. Physical NVMe fetches and whole-process GPU
footprint are separate measurements. The Waf-installed GGUF suite passed
38 cases and 880 assertions; the work-statistics suite passed 21 cases
and 33,429 assertions. The first work-statistics run reached a legacy
high-water fixture that still filled 128 entries. The corrected fixture
filled the new 320-entry bound and verified rejection and null wire
counters after overflow.

The installed CPU MiniNDN run passed two three-epoch requests against the
same independent oracle and emitted both Providers' statistics. Stage0
reported 49,152 routed payload bytes and 12 host slice hits per owned
layer on each request. Stage1 reported 24,576 bytes and 12 hits on its
owned layer on each request. All host/device payload counters were zero
on this CPU fixture. Requester wall times were 2.534 and 1.680 s. Job
`315437` builds the same native statistics source into the runtime image.
Full-distributed acceptance remains open. Local logs and artifact identity:
`results/spec273-runtime-work.tH9xeIoN/`.

### Installed decode-coverage regression and final local check (2026-12-02)

Source `87a0be24`. Waf installed the native Requester, Provider, Authority,
Controller, index, comparator and fixture. The maintained two-Provider
MiniNDN run returned PASS with exactly three committed epochs in both
requests and wall times of 1.579 s and 2.485 s at the Requester. The
comparison rejected early EOS before the required decode epochs, missing
epochs, incorrect handoff identity, changed logits and layer tensors.
All ten processes exited zero without forcing. The exact artifact and
test receipts are under `results/spec273-verified-index-network.hQ3M57hm/`.
