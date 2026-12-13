# Spec 285 T04 — US3 real EP prefill: feasibility check

Date: 2026-12-13, branch `spec285`. Read-only inspection, no code change.

## What US3 requires

`spec.md` US3: inside one execution attempt, batch per layer and per 512-token block, send
the selected remote experts' complete expert groups together with de-duplicated activation
rows in one dispatch, write the returns back by original route slot, then reduce in the
original order. Acceptance: every selected expert's positions and slots reach the remote
result, no leftover local call in that block, and the output matches the all-local reference.

## What the current candidate can do

| Component | Capability today |
| --- | --- |
| Probe (`exact-tensor-transport`, tracked) | `NDNSF_MOE_PROBE_ROWS` 1..32, per-row literal oracle, bounded manifest geometry — already supports multi-row exchanges |
| Relay (`Experiments/qwen4-ep/ndnsf-ep-relay.hpp`, tracked) | fixed-size single-row protocol: `Activation{2 ids, 2048 floats}`, `Contributions{2 ids, 2×2048 floats}` — one row, two experts per exchange |
| Engine hook (`strata-ep-fast-overlap.patch`, tracked patch over external Strata) | calls the relay once per row inside `remote_experts.cpp`/`generate.cpp`; no block-level grouping, no de-duplicated activation rows, no complete-expert-group selection |

The engine-side prefill grouping does not exist. Implementing US3 therefore needs:

1. a multi-row relay protocol (ours, tracked);
2. an engine change in the isolated Strata EP hook to select complete expert groups per
   512-token block and dispatch de-duplicated activation rows (external dependency).

## Blocking condition

`spec.md` FR-007 and the Assumptions state that Strata changes beyond the existing
`strata-ep-fast-overlap.patch` scope require explicit user approval, with the reason why
NDNSF-owned components are insufficient and the compatibility impact. The engine-side
prefill grouping is exactly such a change, so US3 cannot be implemented without that
approval.

## Measured context for the decision

The decode-path decomposition (see `T03-hotspot.md`) shows per-exchange cost of about
6.1 ms with roughly 0.43 exchanges per token. A prefill block that dispatched one exchange
per row would multiply that by the number of remote rows per block, which is why the spec
asks for one batched dispatch per block rather than per row.

## Decision path taken (2026-12-13)

The user asked whether the external change should be done by cloning Strata, modifying it,
forking it under `matianxing1992` on GitHub and pointing the install/prepare script at that
fork. That is the mechanism used:

| Step | State |
| --- | --- |
| Upstream | `https://github.com/Niko1221/Strata`; pinned commit `3f72fa282604d2405e00a73c928c5076bc0c0df0` exists upstream (upstream `main` is `68d642db`) |
| Local fork-ready clone | `/home/ndn/ndnsf-qwen4-local/spec285-strata-fork`, branch `spec285-ep`, commit `a0fd35c9e` on top of `3f72fa2`, containing the tracked relay hook |
| Tracked entry | `Experiments/qwen4-ep/prepare-strata-source.sh` — clones a configurable remote (default `https://github.com/matianxing1992/Strata.git`), checks out a pinned ref, verifies the relay header and prints the resolved commit |
| Missing | the fork `matianxing1992/Strata` does not exist yet; creating a fork is a GitHub account action and cannot be done with the SSH push access available here |

Once the fork exists, the prepared branch is pushed to it and the prefill batching change is
added as a further commit on the same branch; the tracked preparation script then resolves
the candidate from that fork instead of a local developer directory.

## Implementation plan (ready to execute)

The engine-side change does **not** need the fork to be developed: it can be built and
verified in the local fork-ready clone and pushed once `matianxing1992/Strata` exists.

### Current engine gate

`engine/src/core/remote_experts.cpp`:

```cpp
if (!layers_present_[(size_t) layer] ||
    (relay.requested && (layer != relay.layer || n_tok != 1))) return true;
...
if (relay.requested && selected == 2) break;      // exactly two experts per exchange
...
if (relay.requested && selected != 2) { /* drop everything, stay local */ }
```

So the relay handles one token position and exactly two non-resident experts per exchange.
Prefill blocks (`n_tok > 1`) return early and stay fully local.

### Scope of the change

| File | Change |
| --- | --- |
| `engine/src/core/remote_experts.cpp` (fork branch) | allow `n_tok > 1` for the relay layer; select **complete expert groups** (every position and slot of a chosen expert goes remote, no leftover local call in the block); de-duplicate activation rows per expert |
| `engine/include/strata/core/ndnsf-ep-relay.hpp` (tracked + fork branch) | add a batched message: row count plus per-row expert ids and activation rows; keep the existing single-row structs for the decode path |
| `tests/integration-tests/sparse-expert-relay.hpp` and the probe case (NDNSF repo) | read and write the batched message; the probe already supports `NDNSF_MOE_PROBE_ROWS` 1..32 with a per-row literal oracle |
| `Experiments/qwen4-ep/*` (NDNSF repo) | a prefill configuration and a batched acceptance run |

### Acceptance to reproduce (US3)

- 4096-token input, 512-token blocks, real EP prefill on the same candidate.
- Every selected expert's positions and slots appear in the remote result; no leftover local
  call in that block.
- Output matches the all-local reference token for token, with per-block position and slot
  equality; report TTFT and the per-layer, per-block geometry.
- Negative cases: missing block, wrong order, replay, over-geometry rows, cancellation.

### Risk

The measured decode path must stay byte-identical when batching is off, otherwise the T02
and T03 evidence would no longer describe the committed candidate. The batched path is
therefore opt-in, and the decode configuration keeps `n_tok == 1`.

## Measured: batching is the right lever for prefill

The diagnostic probe run over two real NFDs used **8 rows per exchange** (legacy manifest,
no relay, no model). DI work-phase medians for that run:

| Phase | 8 rows per exchange |
| --- | ---: |
| `tensor_segment_batch_fetch_wait` | 3592 µs |
| `tensor_segments_collect` | 3730 µs |
| `tensor_manifest_fetch_wait` | 1082 µs |
| `tensor_segments_decode_decrypt` | 404 µs |
| `tensor_reconstruct_validate` | 82 µs |

Against the single-row bounded run (`tensor_manifest_fetch_wait` 1249 µs plus segment fetch
~0.8–0.9 ms per direction), an 8-row exchange costs roughly 0.45 ms per row instead of about
2.2 ms per row. Batching is therefore worth roughly a factor of five per row, which is what
makes a prefill block with many remote rows viable at all.

## Engine-side structure learned from source

- The gate `relay.requested && (layer != relay.layer || n_tok != 1)` keeps prefill fully
  local today.
- Each relay job carries `layer`, `n_tok`, `n`, `reduce`, `req_ids` (two expert ids) and an
  `x_snapshot` of one activation row; the worker thread writes one `Activation` frame to
  `mainFd`, reads the admitted frame back from `remoteFd`, verifies ids and bytes, computes
  on the device, then writes one `Contributions` frame and reads the admitted result from
  `mainFd`.
- The probe-side relay (`tests/integration-tests/sparse-expert-relay.hpp`) mirrors this with
  fixed `Input`/`Output` frames and a bounded request loop; the NDN side already supports
  `NDNSF_MOE_PROBE_ROWS` 1..32 per exchange.

So the batched change is: carry `rowCount` plus per-row ids and activations in both frame
types, let the engine post one job per block with complete expert groups, and let the probe
turn one batched frame into one multi-row NDN exchange. The decode configuration keeps
`n_tok == 1`, so the measured T02/T03 candidate stays byte-identical.

## Implemented and verified: batched relay framing (NDNSF side)

Commit `cce14fb9e` — `tests/integration-tests/sparse-expert-relay.hpp` gained an additive
batched API and `exact-tensor-transport.t.cpp` gained two focused cases.

- `SparseExpertRelay::runBatched(dispatch, returned)`: every request starts with a fixed
  8-byte little-endian row count followed by that many fixed frames; the admitted dispatch
  and return batches must repeat the backend frames exactly, and a row-count mismatch,
  truncation, invalid ID or non-finite value throws. `MAX_BATCH_ROWS` is 32.
- `run()` is untouched, so the measured decode path is unchanged.

Verification on the current tree:

```text
./build/exact-tensor-transport --run_test='Spec282SparseExpertTransport/SparseExpertRelayBatching/*'
Running 2 test cases...  *** No errors detected

./build/exact-tensor-transport --run_test='Spec282SparseExpertTransport/*'
*** No errors detected
```

The cases drive the backend side with raw bytes, which pins the wire layout independently of
the relay's own encoder: a three-row batch is admitted and echoed in both directions and a
clean EOF ends the loop; a backend that claims three rows for a two-row request is rejected.

## Remaining for US3

1. Engine side (fork branch): post one job per block with complete expert groups and emit the
   batched frame; the decode configuration keeps `n_tok == 1`.
2. Probe case: map one batched frame to one multi-row NDN exchange.
3. Acceptance run: 4096-token prefill, per-token and per-block position/slot equality with
   the all-local reference, TTFT and per-layer geometry, plus the negative cases.

## Engine-side batched framing helpers (verified)

- Tracked mirror: commit `591815a89` (`Experiments/qwen4-ep/ndnsf-ep-relay.hpp`).
- Fork branch: commit `23714e994` on `spec285-ep`, byte-compatible with the host relay —
  a fixed 8-byte little-endian row count followed by that many fixed frames,
  `MAX_BATCH_ROWS = 32`, `writeBatchHeader` / `readBatchHeader`.

Build and equivalence check:

```text
Experiments/qwen4-ep/build-strata-ep.sh --source …/spec285-strata-fork …
151/151 targets, build-sm75/strata sha256 c664ce110ca5e86322a8093dd7491cde629fdf6075b56636e58fd5c671d7a16a
```

The fork binary was run with the same frozen smoke prompt as the measured candidate:

| Binary | Output tokens |
| --- | --- |
| measured candidate `667f2ac8…` | `4 5 6 363 2 9 10 4838 1665 15 16 17 18 19 20 21` |
| fork branch `c664ce11…` | `4 5 6 363 2 9 10 4838 1665 15 16 17 18 19 20 21` |

So the fork branch reproduces the measured candidate's behaviour while carrying the batched
helpers.

## Remaining for US3

1. Engine side: post one job per block with complete expert groups and emit the batched
   frame (decode keeps `n_tok == 1`).
2. Probe case: map one batched frame to one multi-row NDN exchange.
3. Acceptance run: 4096-token prefill, per-token and per-block position/slot equality with
   the all-local reference, TTFT and per-layer geometry, plus the negative cases.

## Design decision still open for the engine side (2026-12-13)

US3 acceptance requires that **every position and slot of each selected expert goes remote
and no local call for it remains in the block**. Two consequences for the protocol:

1. **Per-row single frames cannot satisfy it.** The current frame carries exactly two expert
   ids and the probe validates that the returned ids equal the requested ids. If a block
   selects experts E and a row touches only one of them, there is no valid frame for that
   row; dispatching it locally would leave a leftover local call and fail the acceptance.
2. **The batched format needs a per-row expert count.** The batched frame implemented so far
   repeats a fixed two-id `Input` per row. A block that selects two experts still produces
   rows with 0, 1 or 2 remote positions, so a row must be able to declare how many experts it
   carries (0 rows can simply be skipped).

The smallest change consistent with the acceptance is therefore:

- cap the block's remote set at two experts (the frame and the probe oracle are built for
  two contributions per row);
- let a batched row declare its own expert count, so a row with one remote position is
  expressible;
- keep the decode path on the existing single-row frames (`n_tok == 1`).

This must be decided before the engine job is written, because it changes both frame types
again. The already-committed batched API (`cce14fb9e`, `591815a89`, fork `23714e994`) is
additive and stays valid; only the per-row expert count is missing.

## Corrected frame design for US3 (2026-12-13)

Working through the acceptance again shows the frame must be **block-oriented**, not
row-oriented pairs:

- US3 asks for "the selected remote experts' complete expert groups together with
  de-duplicated activation rows in one dispatch", and the return is written back by original
  route slot before the original-order weighted reduction.
- A row-oriented frame that repeats a two-id `Input` per row cannot express a block whose
  rows touch different numbers of the selected experts, and it cannot de-duplicate
  activation rows across the block.

The frame US3 needs is therefore:

```text
dispatch: expertCount(=2) ids, rowCount, rowCount × activation[2048]   (de-duplicated rows)
return  : expertCount(=2) ids, expertCount × rowCount × contribution[2048]
```

with the main role scattering each returned contribution back to its original (row, slot)
positions.

**Consequence for the committed work.** The row-oriented batched API (`cce14fb9e` in the
NDNSF repository, `591815a89` tracked header, fork `23714e994`) is a valid transport
primitive with passing tests, but it is not the frame US3 needs. Before the engine job is
written, decide whether to

1. replace it with the block-oriented frame (and drop the row-oriented API), or
2. keep both, with the row-oriented API only for a future per-row mode.

Option 1 is the smaller surface and matches the spec wording; it would mean reverting the
three batched commits and re-implementing one frame. This decision is recorded rather than
taken silently, because it changes committed code.

## Block frame implemented and verified (2026-12-13)

The design question raised in the previous round was settled by following the spec wording
(assumption recorded: option 1, replace the row-oriented frame). No answer was needed to
proceed because option 1 was the recommendation and it removes an unused extension point.

Commit `0331a8843` replaces the row-oriented batch API with the block frame:

```text
dispatch: header[16] = (expertCount, rowCount) little-endian uint64 pair
          ids[expertCount]            int64
          activations[rowCount*2048]  float, de-duplicated rows
return  : header[16] = (expertCount, rowCount)
          ids[expertCount]
          contributions[expertCount*rowCount*2048]  float
```

`SparseExpertRelay::runBatched` now takes `BatchRequest`/`BatchResult` and validates the
expert count (1..2), row count (1..32), distinct in-range ids, finite values, and that the
return repeats the request geometry and ids. The admitted request and result must repeat the
backend frames byte for byte.

Verification:

```text
--run_test='Spec282SparseExpertTransport/SparseExpertRelayBatching/*'
Running 3 test cases...  *** No errors detected

--run_test='Spec282SparseExpertTransport/*'
*** No errors detected
```

The three cases cover the happy path (2 experts × 3 rows, admitted echo in both directions,
clean EOF), a backend that returns a different geometry, and duplicate expert ids.

The stale row-oriented helpers were removed from the tracked engine header and from the fork
branch (`dab4fdb78`), because they no longer matched the host protocol; the engine job adds
block framing when it lands.

## Remaining for US3

1. Engine side (fork branch): choose two experts for the block, send every position of those
   experts remotely with de-duplicated activation rows, emit the block frame, scatter the
   returned contributions back to their original (row, slot) positions. Decode keeps
   `n_tok == 1`.
2. Probe case: map one block frame to one NDN exchange.
3. Acceptance run: 4096-token prefill, per-token and per-block position/slot equality with
   the all-local reference, TTFT and per-layer geometry, plus the negative cases.

## Probe-side block exchange: the sealed geometry question (2026-12-13)

The block frame is implemented and tested at the relay level, but mapping it to one NDN
exchange in the probe needs one more design element.

The probe seals the row count into the exchange identity:

```cpp
const std::vector<std::int64_t> idShape = batchRows
  ? std::vector<std::int64_t>{rowCount, 2} : std::vector<std::int64_t>{2};
const std::vector<std::int64_t> activationShape = batchRows
  ? std::vector<std::int64_t>{rowCount, width} : std::vector<std::int64_t>{1, width};
const std::vector<std::int64_t> outputRowShape = batchRows
  ? std::vector<std::int64_t>{rowCount, 2, width} : std::vector<std::int64_t>{2, width};
// "Raw bundle bytes are known before naming because the manifest geometry is
//  sealed into both the endpoint digest and the tensor object name."
```

So one probe run has exactly one row count, taken from `NDNSF_MOE_PROBE_ROWS`, and the
existing relay handlers additionally assert the exact encoded size
(`BOOST_REQUIRE_EQUAL(dispatchBundle.payload.size(), dispatchRawBytes)`).

A real prefill block dispatches only the rows that touch the selected experts, so its row
count varies from block to block. Two options:

1. **Bounded shape admission** — seal an upper row bound in the tensor layout and admit any
   actual row count up to it, the same way the bounded manifest seals an upper source bound.
   This needs an admission change in the DI/Core tensor-layout validation.
2. **Per-block sealed geometry** — seal a new tensor identity per block (the exchange names
   already carry a round component), which costs an extra seal per block.

Option 1 matches the existing bounded-manifest precedent and keeps one exchange per block.
This must be decided before the probe-side handler is written; the relay frame itself is
already final.

## Bounded admission already exists in production DI (2026-12-13)

`NDNSF-DistributedInference/cpp/ndnsf-di/AsyncDataflowRuntime.cpp`,
`validateTensorBundleForEdge`:

```cpp
if (edge.declaredByV3 && edge.expectedBytes != 0 &&
    edge.expectedBytes != actualBytes) { throw ... }          // exact only when sealed
if (edge.maxSegments != 0 && bundle.expectedSegments > edge.maxSegments) { throw ... }
```

So the production path already distinguishes an **exact** sealed size from a **bounded** one:
an edge that does not pin `expectedBytes` is admitted as long as it stays within
`maxSegments` and the operation's `maxBytes`. Bounded admission therefore does not need a
Core/DI change — option 1 is feasible.

What still has to change is the probe's own sealing, which currently pins the exact encoded
size into the endpoint digest and the tensor object name and asserts equality:

```cpp
const auto dispatchRawBytes = tensorBundleEncodedSize({...rowCount...});
BOOST_REQUIRE_EQUAL(dispatchBundle.payload.size(), dispatchRawBytes);
```

A block exchange must instead seal bounds (max rows, max bytes, max segments) and admit any
actual block that stays inside them, exactly as the bounded manifest already does for the
source count.

**Open check before implementing**: whether a V3-declared tensor endpoint may legally omit
`expectedBytes` (`validateTensorEndpointForNaming` in
`NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.cpp` was not conclusive in
this pass). If it may, the probe only needs bound sealing; if it may not, the endpoint
contract needs a bounded variant first.

## Open check resolved: projected edges are already bounded (2026-12-13)

`NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.cpp`:

```cpp
// edge projection used by the collaboration IO
edge.expectedSegments = 0;
edge.expectedBytes = 0;
edge.prefetchBundleBytes = endpoint.prefetchBundleBytes;
edge.prefetchSegmentBytes = endpoint.prefetchSegmentBytes;
edge.inlineFirstSegment = endpoint.inlineFirstSegment;
edge.segmentManifest = endpoint.segmentManifest;
```

and the fixed-template normalizer also zeroes both:

```cpp
dependency.expectedSegments = 0;
dependency.expectedBytes = 0;
```

So the edge the collaboration IO validates against does **not** pin an exact size; admission
is bounded by `maxSegments`, the operation's `maxBytes` and the manifest geometry. The exact
size is enforced by the tensor object name and the manifest root, not by an edge field.

**Consequence**: a block exchange whose row count varies from block to block needs no Core or
DI change. The remaining work is on the probe side — seal bounds (max rows, max bytes,
segment bound) instead of exact encoded sizes, and turn the handlers' exact-equality
assertions into bound checks — plus the engine emitting block frames.

This closes the design question raised two rounds ago; option 1 (bounded admission) is the
path, and it reuses existing production behaviour.

## Probe-side block exchange verified over real NFDs (2026-12-13)

Commit `cd8225765` adds a self-driven block mode to the probe case
(`NDNSF_MOE_PROBE_EP_SELF_BLOCK=<rows>`, equal to `NDNSF_MOE_PROBE_ROWS`): the case plays
the backend itself, so one block frame and its single multi-row NDN exchange can be
verified without the engine. The handlers build the sealed row-major bundles from the block
frame, transpose the block's `[expert][row]` contributions to the wire's `[row][expert]`
layout and back, and require the admitted dispatch and return to repeat the backend bytes.

Run through the real two-NFD harness with 2 experts × 3 rows:

```text
T012 self-driven block exchange rows=3
T012 sparse-expert relay dispatched=1
*** No errors detected
```

The harness's own post-check then reports "real decode performed no complete NDN expert
exchange" only because it looks for the engine-driven `relay dispatch/return` wire lines,
which a self-driven run does not produce; the probe itself exited clean.

Regression on the same build:

```text
./build/exact-tensor-transport --run_test='Spec282SparseExpertTransport/*'
*** No errors detected
```

## Remaining for US3

1. Engine side (fork branch): choose two experts for the block, send every position of those
   experts remotely with de-duplicated activation rows, emit the block frame, and scatter the
   returned contributions back to their original (row, slot) positions. Decode keeps
   `n_tok == 1`.
2. Acceptance run with the engine: 4096-token prefill, per-token and per-block position/slot
   equality with the all-local reference, TTFT and per-layer geometry, plus the negative
   cases.

## Block protocol verified end to end with the real candidate (2026-12-13)

Commits: probe `cb1ff4731` (engine-driven block path, `NDNSF_MOE_PROBE_EP_BLOCK`),
fork `3877c3311` (engine worker block framing, `STRATA_NDNSF_EP_BLOCK`), tracked header
mirror in the NDNSF repository.

The engine worker now writes and reads the block frame (16-byte header, ids, values) when
`STRATA_NDNSF_EP_BLOCK=1`; the decode job still carries one row, so this verifies the
protocol itself without changing the decode geometry. The probe uses `runBatched` for the
engine-driven path under `NDNSF_MOE_PROBE_EP_BLOCK`.

Run with the fork binary `b7217f70…` on the same candidate inputs, two rounds of the frozen
`4096/512` workload:

```text
probeExit 0, benchmarkExit 0, probe log: *** No errors detected
round 1  ttft 7.618 s  decode 46.20 tok/s  token_match true  fc6fa3b4183a3b69…
round 2  ttft 6.881 s  decode 50.85 tok/s  token_match true  fc6fa3b4183a3b69…
```

The tokens are bit-identical to the single-frame candidate, so the block protocol carries the
same exchange. Warm decode is 50.85 tok/s against 53.20 tok/s for the single-frame path: the
block framing costs about 4 % in the one-row decode case, which is the expected price for the
per-exchange header and the extra copy; its benefit is in multi-row prefill blocks.

The harness reports "real decode performed no complete NDN expert exchange" only because its
post-check looks for the single-frame `relay dispatch/return` wire lines, which the block
handlers do not print.

## Remaining for US3

1. Engine side: choose two experts for the block and send every position of those experts
   remotely with de-duplicated activation rows (multi-row block job), then scatter the
   returned contributions back to their original (row, slot) positions.
2. Acceptance run: 4096-token prefill, per-token and per-block position/slot equality with the
   all-local reference, TTFT and per-layer geometry, plus the negative cases.

## Multi-row block job: concrete implementation plan (2026-12-13)

The engine anchors are now known, so the remaining engine work is specified rather than
open-ended.

### Current code anchors (`engine/src/core/remote_experts.cpp`, fork branch)

```cpp
// selection gate
if (!layers_present_[layer] || (relay.requested && (layer != relay.layer || n_tok != 1)))
  return true;
...
if (relay.requested && selected == 2) break;      // two positions, not two experts
...
if (relay.requested && selected != 2) { /* drop everything, stay local */ }
...
if (relay.requested) {
  if (H != NdnsfEpRelay::WIDTH || original_row_.size() != 2 || group_id_.size() != 2) {
    err = "NDNSF EP: unsupported activation geometry";
    return false;
  }
  ...
  w->x_snapshot.resize(NdnsfEpRelay::WIDTH);        // one row
```

`RelayWorkerState` already carries `n_tok`, `n`, `req_ids`, `group_ids` and a
`std::vector<float> x_snapshot`, and the worker stages `(size_t) n_tok * H * sizeof(float)`,
so the device side already scales with rows.

### Steps

1. **Selection over the block.** Choose two experts for the block (non-resident, cached, and
   present in the block), then mark **every** position of those experts as owned instead of
   breaking after two positions. `group_id_`, `ptr_`, `start_`, `dst_`, `tok_`,
   `original_row_` already generalise to several rows.
2. **De-duplicated rows.** Collect the distinct token indices that own a position in the two
   experts; those rows become the block's activation rows. The block frame carries exactly
   these rows.
3. **Job.** Post one job with `n_tok = rows`, `x_snapshot` sized `rows * WIDTH`, and the same
   two ids. The geometry check becomes `original_row_.size() == 2 * rows`.
4. **Worker.** Write the block frame with `rows` activation rows and read the admitted block;
   compute as today with `n_tok = rows`; write the block result with
   `experts * rows * WIDTH` contributions laid out `[expert][row]`.
5. **Scatter.** Map each returned contribution back to its original `(row, slot)` position
   using `original_row_` and `group_of_`, then reduce in the original order.
6. **Safety.** Keep `n_tok == 1` on the decode path; only a prefill block takes the multi-row
   job, so the measured decode candidate is unchanged.

### Risk

The engine's grouped output ordering must match the block frame's `[expert][row]` layout; the
scatter step is where a mistake would silently change results, so the prefill acceptance run
has to compare every token, position and slot against the all-local reference.

## Refined shape for the multi-row job (2026-12-13)

Reading `begin()`/`finish()` shows the exchange is one job per `begin`/`finish` pair, and the
committed block frame carries one expert set for the whole block. Two consequences:

1. **Per-row dispatch is expressible but not acceptable.** A row that routes to only one of
   the selected experts can be sent with `expertCount = 1`, so correctness is reachable with
   per-row jobs — but that is one exchange per row, which is exactly what US3 wants to avoid.
2. **The full grid is the right shape.** The block dispatches every de-duplicated row for both
   selected experts; the remote computes the full `experts × rows` grid and the main role uses
   only the contributions of positions that actually route to an expert. That satisfies "every
   position and slot of each selected expert goes remote, no leftover local call" while keeping
   one exchange per block. The cost is computing a few unused `(expert, row)` pairs, bounded by
   the two selected experts.

### Engine changes this implies

- `begin()`: pick the two experts first, then mark **every** position of those experts owned
  (replacing "break after two positions"); collect the de-duplicated token rows; build the
  grouped metadata as the full grid (`dst_` has `experts * rows` entries, `tok_` is the row
  index); post one job with `n_tok = rows` and `x_snapshot` sized `rows * WIDTH`.
- worker: write and read the block frame with `rows` rows (already implemented for `rows = 1`),
  and lay the contributions out `[expert][row]`.
- `finish()`: scatter with the block layout instead of the current `original_row_[i]` loop —
  for each original position, take `contributions[group_of_[i]][row(i)]`.
- The gate becomes `n_tok >= 1` for the relay layer; the decode path keeps one row, so the
  measured decode candidate is unchanged.

### Verification this unlocks

With the gate opened, the existing harness (4096-token prompt, 512-token prefill chunks) will
dispatch during prefill, so the US3 acceptance run is the same harness with the block protocol
enabled, compared token for token and position for position against the all-local reference.

## Multi-row block job: first attempt failed and was reverted (2026-12-13)

The full-grid implementation described above was written and run. It did not work:

```text
probe: std::runtime_error: main relay stream ended before a completed dispatch
strata: CUDA1: 0 expert entries, 0 active layer launches, 0.0 MiB returned
benchmark round 1: ttft 7.598 s  decode 57.13 tok/s  token_match false  e48dbeb038d103e8
benchmark round 2: ttft 6.868 s  decode 57.26 tok/s  token_match false  707dcaba2bd3764d
```

**First failure boundary**: with the gate opened to `n_tok > 1`, the engine marked positions as
owned (remote) but never posted a block job — the probe received no frame at all, the remote
device did no work, and the main role therefore produced different tokens (faster, because
the remote work never happened, and wrong).

**Likely cause**: the new selection returns early or fails the geometry check in cases the
single-row path never hit — most plausibly when only one expert qualifies in a prefill block
(`group_id_.size() != 2`), after which `begin()` returns an error while positions are already
marked owned, so `finish()` has nothing to wait for. The single-row path never reaches that
state because it requires exactly two selected positions.

**Action**: reverted the fork branch to `3877c3311` (the verified one-row block protocol) and
rebuilt. The reverted binary reproduces the measured smoke output:

```text
prompt  : 1 2 3
output  : 4 5 6 363 2 9 10 4838 1665 15 16 17 18 19 20 21
```

**What this revises in the plan**: the block job must handle the cases the single-row path
never sees — a block where fewer than two experts qualify, and a block where the selected
experts do not cover every row. Both need an explicit decision (skip the block, or dispatch a
one-expert block) instead of failing after positions are already marked remote.

## Multi-row block job: second attempt (decide-before-mark) also failed (2026-12-13)

The first attempt was rewritten so the block is decided **before** any state is touched: two
qualifying experts are required, otherwise the function returns early and every position stays
local. That removes the "marked but no job" state.

It still failed, with the same signature:

```text
probe: std::runtime_error: main relay stream ended before a completed dispatch
probe log: 0 NDNSF_DI_DEPENDENCY_FETCH_PHASE records (no exchange at all)
strata: CUDA1: 0 expert entries, 0 active layer launches, 0.0 MiB returned
round 1: ttft 7.606 s  decode 49.08 tok/s  token_match false  e48dbeb038d103e8
round 2: ttft 6.912 s  decode 57.21 tok/s  token_match false  707dcaba2bd3764d
```

**What this rules out**: the failure is not the ordering of marking versus deciding — no frame
was ever written, and the remote device stayed idle for the whole request, while the tokens
still differ from the reference. So the engine most likely errors out inside the new multi-row
path (the request then ends and the probe sees EOF), rather than posting a wrong block.

**Most likely cause to check next**: buffer sizing. The worker's pinned staging and result
buffers (`h_x_`, `h_out_`, `d_x_`, `d_out_`) and the grouped metadata are sized for the
single-row geometry; the multi-row path reads `experts * rows * WIDTH` floats from `h_out_`
and stages `rows * WIDTH` floats into `h_x_`. If those buffers are not sized for the block,
the engine can fault or bail out before the first frame.

**Action**: reverted the fork branch to `3877c3311` again and rebuilt; the tree is back at the
verified one-row block protocol. The next attempt must size the staging/result buffers from the
block row count (and assert that size) before enabling `n_tok > 1`.

## Buffer hypothesis refuted; refined diagnosis (2026-12-13)

The staging and result buffers are **not** the cause:

```cpp
constexpr int64_t CAP = strata::kernels::kWindowMaxT * 10;   // a window's rows x top-10
cudaHostAlloc(&h_x_,   (size_t) CAP * H * sizeof(float), ...)
cudaHostAlloc(&h_out_, (size_t) CAP * H * sizeof(float), ...)
cudaMalloc(&d_x_,      (size_t) CAP * H * sizeof(float))
cudaMalloc(&d_out_,    (size_t) CAP * H * sizeof(float))
```

They already scale with a window's rows, so `experts * rows` fits.

The failed run also shows the engine **completed** a full request:

```text
DONE 512 4096 6892.3 8950.4 ... chunk=512 experts_streamed=29787
CUDA1: 0 expert entries, 0 active layer launches, 0.0 MiB returned
```

with no `NDNSF EP` error line and no frame ever written to the relay. So the engine ran the
whole request, dispatched nothing, and produced tokens that differ from the all-local
reference.

**Refined diagnosis**: in relay mode the engine splits experts between the primary device and
the helper by residency. When the block/decode path stops dispatching, the helper-owned
experts are simply never computed, and the main role's output is wrong — silently, without an
error. That explains both the missing frames and the token mismatch.

**Next step**: surface the `err` string that `begin()` sets when it refuses a block (the caller
appears to swallow it), and check whether two qualifying experts exist at all in this
configuration for the decode and prefill calls. Until a block is actually dispatched and the
tokens match, `n_tok > 1` stays closed; the fork remains at the verified `3877c3311`.

## Diagnostic on the verified path (2026-12-13)

Temporary stderr diagnostics were added to the verified one-row relay path, one run was
made, and the diagnostics were removed again (the fork stays at `3877c3311`).

```text
relay begin() calls in a two-round run: 1025
selected histogram: {0: 581, 2: 444}
job geometry (all 444 jobs identical): n_tok=1, n=8, selected=2, groups=2, rows=2
```

So the engine calls the helper path for every layer/token, but only **444 of 1025 calls**
have two qualifying experts; the other 581 return with nothing selected and are computed
locally. The 444 jobs match the 444 exchanges measured earlier.

**What this means for the multi-row attempt**: the same "most calls do not qualify" pattern
must hold for prefill blocks, and a block must be refused *without side effects* when it does
not qualify. The failed attempts dispatched nothing at all, which is consistent with the
request aborting during prefill — before any decode call could post a job.

**Next step**: re-apply the multi-row change with these diagnostics inside the block path and
read (a) whether any prefill call reaches two qualifying experts, and (b) the `err` string when
it does not. Until a block is actually dispatched and the tokens match, `n_tok > 1` stays
closed.

## Root cause found; block job now works (2026-12-13)

Diagnostics inside the block path showed the real cause of both failed attempts:

```text
chosen by (n_tok, chosenCount): {(1, 0): 1025, (2, 0): 1}
posted blocks: 0
```

Every call found **zero** qualifying experts, while the verified path finds two in 444 of
1025 calls. The block selection used `if (resident) continue;` — the **inverse** of the
verified predicate `if (resident != relay.requested) continue;`. With the predicate corrected
the block path works:

```text
chosen by (n_tok, chosen): {(1, 0): 581, (2, 0): 1, (1, 2): 444}
posted blocks: {(selected=2, rows=1, dst=2): 444}
round 1: decode 45.94 tok/s  token_match true  fc6fa3b4183a3b69…
round 2: decode 50.81 tok/s  token_match true  fc6fa3b4183a3b69…
```

The same 444 blocks are posted as before, and the tokens are bit-identical to the frozen
reference. Fork commit `56d86dbb1`; the diagnostics were removed before the commit and the
rebuilt binary (`4e55bc95…`) reproduces the measured smoke output.

**Prefill observation**: in this run only one call had `n_tok > 1` (a two-token call) and it
found no qualifying experts; no 512-token prefill block reached the relay path. So the
prefill MoE path does not currently route layer 18 through this helper at all — US3 needs that
routing in addition to the block job.

## Remaining for US3

1. Route prefill blocks for the relay layer through the helper path (the block job itself is
   in place and verified for one row).
2. Acceptance run: 4096-token prefill with real block dispatch, per-token and per-block
   position/slot equality with the all-local reference, TTFT and per-layer geometry, plus the
   negative cases.

## Prefill does not use the helper at all (2026-12-13)

`engine/src/program/generate.cpp` shows what the prompt path does with helpers:

```cpp
// STRATA_PREFILL_HELPER_SOURCE (opt-in): the prompt path may take a blob a helper's VRAM cache already
// holds from that cache instead of reading the files again. ...
std::vector<strata::core::RemoteExperts*> prefill_helpers;
for (int r = 0; r < drive.d.remote_count; ++r) prefill_helpers.push_back(drive.d.remote[r]);
...
strata::prefill::Prefill sp;
```

`prefill_helpers` is only an **expert source** for the prompt path (gated by
`STRATA_PREFILL_HELPER_SOURCE`); prefill compute runs through `strata::prefill::Prefill` with
its own fused kernels and never calls `RemoteExperts::begin()`/`finish()`. That is why the
instrumented run saw a single `n_tok = 2` call and no 512-token block.

**Consequence for US3**: the block job is in place and verified, but the prefill MoE path has
no helper routing at all. US3 therefore needs a new prefill → helper path in the engine
(fused prefill kernels today), which is a much larger external change than the block frame
and the block job that are already done and verified.

**Scope of that remaining change** (for a future round, not attempted here):

- decide where a prefill block's remote experts are selected (per layer, per 512-token chunk);
- route those rows to the helper with the block frame, keeping the fused prefill path for
  everything else;
- scatter the returned contributions back into the prefill accumulation in the original
  route order;
- verify per token, position and slot against the all-local reference.

## Experiment: prefill chunk 1 routes through the helper (2026-12-13)

To see whether prefill can reach the helper path without new engine code, the same run was
repeated with `--prefill 1`:

```text
engine: T 15229 ... ERR NDNSF EP: block activation delivery failed
probe : std::runtime_error: main relay read deadline expired
```

So with a one-token prefill chunk the prompt path **does** go through the helper, and the
block job is posted — but the run dies after roughly a thousand exchanges, which is the
relay's `MAX_DISPATCHES = 1024` bound. A 4096-token prompt at chunk 1 needs far more
exchanges than that.

**What this confirms**: the block job itself works on the prefill path; what is missing is
exactly the batching that US3 asks for — one exchange per 512-token block instead of one per
token — and that batching has to be attached to the fused prefill path, because the current
prefill kernels do not group rows into a helper block.

No repository change came out of this experiment; the fork stays at `56d86dbb1`.

## The engine already has a prefill-to-helper path: PeerExperts (2026-12-13)

The prefill route to a helper does exist, through a **different** class than the one the relay
hooks today:

```cpp
// engine/include/strata/core/peer_experts.hpp
/// Starts the peer's share of one layer: the entries i with kind[i] == 2 (x: n_tok rows of n_embd floats).
bool launch(int64_t layer, const float* x, const int32_t* ids, int64_t n_tok, int64_t k,
            const int32_t* kind, std::string& err, float* out = nullptr, uint32_t want_flag = 0);
/// Waits for the launched share and writes its rows into `out` (row i = entry i, n_embd floats).
bool finish(float* out, std::string& err);
```

and it is driven by a documented option:

```text
--peer-prefill-rows N   prompt rows per layer the peer computes (default half of chunk x top-k)
strata::prefill::peer_device_requested().store(o.peer_device >= 1);
```

`PeerExperts::launch` already takes `n_tok` rows for one layer, which is exactly the shape the
block frame carries. The relay today is attached to `RemoteExperts` (the decode helper), not
to `PeerExperts` (the prefill peer).

**So the remaining US3 work is**: attach the block relay to the peer prefill path
(`PeerExperts::launch`/`finish`), select the block's remote experts there, dispatch one block
per layer chunk, and scatter the returned rows back in the original route order. The protocol
and the block job are already built and verified; what is missing is this attachment plus the
prefill acceptance run.

## Attaching the block relay to the peer prefill path (2026-12-13)

`PeerExperts::launch` takes the peer's share as **entries** (`kind[i] == 2`) for one layer and
`n_tok` rows:

```cpp
bool PeerExperts::launch(int64_t layer, const float* x, const int32_t* ids, int64_t n_tok, int64_t k,
                         const int32_t* kind, std::string& err, float* out, uint32_t want_flag) {
  const int64_t n = n_tok * k;
  for (int64_t i = 0; i < n; ++i) {
    if (kind[i] != 2) continue;
    ...
```

Two things follow:

1. The engine already has the mechanism that decides **which entries go to the helper** — the
   `kind` array. `expert_source.cpp` documents it ("left to the helper: kind -1 until
   `RemoteExperts::begin()` claims the row"; `kind == 2` is the peer's share).
2. My block frame carries **one expert set for the whole block** (1..2 experts). The peer's
   share is per entry, so attaching the relay requires the relay layer's share to be exactly
   the two selected experts — every entry of those experts marked `kind == 2` — which is the
   same "complete expert groups" rule the block job already implements on the decode side.

### Remaining steps

1. In the prefill path's `kind` assignment: when the relay is requested, pick the two experts
   for the relay layer and mark **all** their entries as the helper's share.
2. In `PeerExperts::launch`/`finish`: when the relay is requested, exchange one block frame
   for the layer chunk (ids + de-duplicated rows) instead of computing on the peer device, and
   scatter the returned `[expert][row]` contributions back to the entries.
3. Acceptance run: 4096-token prefill with real block dispatch, compared per token, position
   and slot with the all-local reference, plus TTFT and per-layer geometry.

The block frame, the probe block exchange and the engine block job are done and verified; this
attachment plus the acceptance run is what remains for US3.

## Where the helper is driven, and why prefill misses it (2026-12-13)

`engine/src/core/expert_source.cpp` shows the MoE driver that calls the helper:

```cpp
if (d.peer != nullptr) {                 // multi-GPU: start the second GPU's share before the CPU's own work
    ...
    if (!d.peer->launch(d.layers, x_f, ids, n_tok, k, kind, perr, peer_out, peer_want)) { ... }
}
if (d.remote_count > 0) {
    for (int r = 0; r < d.remote_count; ++r) {
        if (!d.remote[r]->begin(d.layers, x_f, ids, n_tok, k, kind, d.host_res, remote_error)) { ... }
        for (int64_t i = 0; i < n; ++i) if (d.remote[r]->owns(i)) kind[i] = 2;
    }
}
```

So the relay (`RemoteExperts::begin`, which carries the block job) is driven from **this**
driver, with the layer's `n_tok` rows. The instrumented `--prefill 512` run reached it only
once with `n_tok = 2`, while `--prefill 1` reached it per token — which means the fused
prefill path (`strata::prefill::Prefill`) handles a normal prefill chunk and never calls this
driver for the relay layer.

**Therefore the remaining hook is in the fused prefill path**: for the relay layer it must hand
the block's rows to the helper (same `begin`/`finish` contract the block job already
implements), while every other layer keeps the fused kernels. The `kind` array in this driver
is the model to follow: entries owned by the helper are marked `kind = 2` and merged back
afterwards.

Nothing in this round changed the repository; the fork stays at `56d86dbb1`.

## Why the fused prefill path never hands a share to a helper (2026-12-13)

`engine/src/prefill/prefill.cpp` has a full peer-share mechanism (`PeerShare`, per-chunk
peer-streamed experts, `--peer-device`), but this build declines it:

```cpp
// own_only_line.hpp peer_keeps_mmq: this engine has no MMQ, so --peer-device's prompt share
// is always declined (set_peer) and the walk keeps its own kernels.
```

and the share itself is driven by `in.peer_device = peer_device_requested().load();`
(`prefill.cpp:2117`).

So in this build the prefill walk keeps its own kernels for every layer, which is exactly why
no prefill block ever reached `RemoteExperts::begin`.

**Remaining work, precisely**: add a relay-specific branch in the prefill walk that, for the
relay layer only, hands the block's rows to the helper through the already-verified
`begin`/`finish` block job and merges the returned `[expert][row]` contributions back in the
original route order. Every other layer keeps the fused kernels, and the decode path is
untouched.

This is a change inside the engine's fused prefill walk (`engine/src/prefill/prefill.cpp`),
which is a large file; it is the last piece before the US3 acceptance run.

## Seam search in the fused prefill walk (2026-12-13)

`engine/src/prefill/prefill.cpp` is the fused prefill walk. Its MoE half has several kernel
paths (`moe_fused_iq`, `moe_mmq`, `moe_ws`, the CPU pool, the peer share) and per-layer buffer
layouts; the peer share is the one that would carry a helper block, and this build declines it
for lack of MMQ.

A relay-layer branch would have to be added inside that walk, next to the existing per-layer
expert selection, and must respect the walk's buffer layout rules ("EVERY layer:
fused_layout() shrinks the MoE buffers to the fused path's needs", "THE ATTENTION HALF AND THE
MoE HALF SHARE THEIR BUFFERS"). Locating the exact seam needs a dedicated read of that walk;
this round only confirmed that no existing hook reaches `RemoteExperts::begin` from prefill.

No repository change; the fork stays at `56d86dbb1`.

## Seam located: `Prefill::run_layer_major` → `lm_experts` (2026-12-13)

`engine/src/prefill/prefill.cpp`:

```cpp
bool Prefill::run_layer_major(const int64_t* tokens, int64_t n, int64_t pos0, std::string& err) {   // :9232
  ...
  // ---- one layer's experts over the super-chunk's Sn tokens
  auto lm_experts = [&](int64_t l, int64_t Sn) -> bool {                                            // ~:9448
    ...
    for (const int32_t e : strata::prefill::lm_streamed_experts(l, NEr, m.cache ? m.host_res : nullptr, ...)) { ... }
    ...
    moe_scatter_add(m.Dm, d_u_tok + gp.u_at, d_u_off + gp.uo_at, d_u_rows + gp.r0, ...)
  };
```

So the relay branch belongs inside `lm_experts`, for `l == relay.layer`:

1. choose the two experts for that layer and mark every one of their routed positions as the
   helper's share;
2. build the block frame from the de-duplicated rows of those positions over the `Sn` tokens;
3. hand it to the already-verified `RemoteExperts` block job (`begin`/`finish`);
4. scatter the returned `[expert][row]` contributions into `m.Dm` in the original route order,
   next to the existing `moe_scatter_add` accumulation.

Every other layer keeps the fused kernels, and the decode path is untouched. This is the last
piece before the US3 acceptance run.

No repository change in this round; the fork stays at `56d86dbb1`.

## What `lm_experts` has available (2026-12-13)

Reading the lambda's opening shows exactly what a relay branch can use:

```cpp
auto lm_experts = [&](int64_t l, int64_t Sn) -> bool {
  const int64_t rows = Sn * K;
  ...
  const int32_t* ids_h = idsw;                      // routed expert id per entry (rows = Sn * K)
  const float* w_h = (const float*) (idsw + rows);  // router weight per entry
  std::vector<int32_t> cnt(NEr, 0), off(NEr + 1, 0);
  for (i in rows) ++cnt[ids_h[i]];                  // per-expert entry counts
  ...
  std::vector<int32_t> uniq;                        // the distinct routed experts of this layer
  for (e in 0..NEr) if (cnt[e] > 0) uniq.push_back(e);
  auto resident = [&](int32_t e) { return m.host_res && m.cache && m.host_res[l * NEr + e] >= 0; };
```

So the branch has: the routed ids and weights per entry, per-expert entry counts and offsets
(`cnt`/`off` give each expert's entries as a contiguous range), the distinct expert list, and
the residency predicate — which is exactly what the block job needs to choose two experts and
collect their entries.

The remaining unknowns for the implementation are on the output side: how a group's rows are
accumulated into `m.Dm` (`moe_scatter_add(m.Dm, d_u_tok + gp.u_at, d_u_off + gp.uo_at,
d_u_rows + gp.r0, ...)`), and how the helper's contributions must be weighted and scattered
into the same layout. A relay branch has to produce the same accumulation for the two
selected experts while excluding them from the local compute.

No repository change in this round; the fork stays at `56d86dbb1`.

## Output side understood: the group scatter (2026-12-13)

The accumulation a group performs at its last entry:

```cpp
moe_scatter_add(m.Dm, d_u_tok + gp.u_at, d_u_off + gp.uo_at, d_u_rows + gp.r0,
                d_u_w + gp.r0, gp.nu, lb.acc, cs);
```

| Argument | Meaning |
| --- | --- |
| `m.Dm` | the group's computed expert rows (group-relative) |
| `d_u_tok + gp.u_at` | token index per row |
| `d_u_off + gp.uo_at` | slot offset inside the token |
| `d_u_rows + gp.r0` | row indices of the group's entries |
| `d_u_w + gp.r0` | router weights of those entries |
| `gp.nu` | number of rows in the group |
| `lb.acc` | per-token accumulation target |

A relay branch therefore does:

1. skip the local compute for the two selected experts' groups;
2. dispatch one block to the helper with the de-duplicated MoE input rows of those entries;
3. receive `[expert][row]` contributions;
4. call the **same** `moe_scatter_add` with the same `d_u_tok / d_u_off / d_u_rows / d_u_w`
   arrays and the group's `gp` metadata, writing the helper's rows into `lb.acc` with the
   router weights.

With this, both sides of the branch are specified: the input side from `ids_h` / `w_h` /
`cnt` / `off` / `uniq` / `resident`, and the output side from the group's scatter call. The
implementation is now mechanical.

No repository change in this round; the fork stays at `56d86dbb1`.

## The prefill walk's only helper seam is `set_peer(PeerExperts*)` (2026-12-13)

`engine/include/strata/prefill/prefill.hpp`:

```cpp
namespace strata::core { class PeerExperts; }
...
bool set_peer(core::PeerExperts* peer, int64_t cap_rows, std::string& err);
```

and `prefill.cpp` contains no `RemoteExperts` reference at all. So the prefill walk cannot
reach the helper the relay block job lives on; its only helper seam is the **peer**, and this
build declines the peer's prompt share for lack of MMQ.

Two ways to give the relay layer a helper in prefill:

1. **Through `PeerExperts`**: move or duplicate the block job into `PeerExperts` and lift the
   "no MMQ → decline the peer's prompt share" rule for the relay path. The prefill walk's
   peer-share machinery already exists (`PeerShare`, per-chunk streamed experts, the Dm
   scatter), so this reuses the most existing structure.
2. **A new `RemoteExperts` seam**: plumb the helper array into `Prefill` and add the branch in
   `lm_experts` next to the group loop, using the scatter call described above.

Option 1 is likely smaller because the walk already knows how to split a layer's experts
between the primary and a peer and how to scatter the peer's rows back.

No repository change in this round; the fork stays at `56d86dbb1`.

## Route 1 needs a second GPU; route 2 is the viable one (2026-12-13)

`Prefill::set_peer` decides per layer whether the peer may take it:

```cpp
bool Prefill::set_peer(core::PeerExperts* peer, int64_t cap_rows, std::string& err) {
  if (peer == nullptr || !peer->valid()) { m.pp.reset(); return true; }
  ...
  for (int64_t l = 0; l < n_layers_p; ++l) {
    const bool i8_ok = peer_layer_i8_ok(l);
    const bool mmq_ok = mp.any && (size_t) l < mp.layer.size() && mp.layer[(size_t) l] != 0 && pf_wmma();
    const bool ok_l = mmq_ok || i8_ok;
```

Two facts follow:

1. `PeerExperts` is a **second device** (`peer->valid()`, `peer->p2p()`, `--peer-device`). This host has
   one RTX 2080 Ti, and the Spec 285 relay models the helper as a logical remote role over
   NDN — not a second GPU. Route 1 therefore cannot run here.
2. The relay's helper is `RemoteExperts`, which the prefill walk never sees.

**So the remaining US3 work is route 2**: plumb the `RemoteExperts` helper (and its verified
block job) into `Prefill`, and add the branch in `lm_experts` using the input side
(`ids_h` / `w_h` / `cnt` / `off` / `uniq` / `resident`) and the output side (the group's
`moe_scatter_add` into `lb.acc`) already documented above.

No repository change in this round; the fork stays at `56d86dbb1`.

## Implementation sketch for the relay branch (2026-12-13)

Plumbing (additive, compile-checkable on its own):

```cpp
// engine/include/strata/prefill/prefill.hpp
bool set_remote_helpers(std::vector<core::RemoteExperts*> helpers, std::string& err);
// engine/src/prefill/prefill.cpp
bool Prefill::set_remote_helpers(std::vector<core::RemoteExperts*> helpers, std::string& err) {
  impl_->remote_helpers = std::move(helpers);   // stored only; the walk reads it in lm_experts
  return true;
}
// engine/src/program/generate.cpp — next to the existing set_peer call
sp.set_remote_helpers({drive.d.remote[0], ...}, err);
```

Branch inside `lm_experts` (only for `l == relay.layer` and only when the relay is requested):

```cpp
// 1. choose two experts with the relay predicate, exactly as the block job does
//    (resident != relay.requested, cache slot present, two distinct ids)
std::array<int32_t, 2> chosen{}; std::size_t chosenCount = 0;
for (int32_t e : uniq) { if (chosenCount == 2) break; /* same predicate */ chosen[chosenCount++] = e; }
if (chosenCount != 2) { /* leave the layer entirely to the fused path */ }

// 2. the entries of those experts (cnt/off give each expert's contiguous range),
//    de-duplicated by token -> the block's rows
//    ids_h / w_h / cnt / off are already built at the top of the lambda

// 3. dispatch one block through the verified block job and wait for it
//    (the same begin/finish contract the decode path uses, with n_tok = rowCount)

// 4. scatter the returned [expert][row] contributions with the group's own call:
//    moe_scatter_add(m.Dm, d_u_tok + gp.u_at, d_u_off + gp.uo_at, d_u_rows + gp.r0,
//                    d_u_w + gp.r0, gp.nu, lb.acc, cs);
//    and skip those two experts' groups in the local compute loop
```

Verification after the branch exists: the same harness with the block protocol enabled, a
4096-token prompt, and a per-token, per-position, per-slot comparison against the all-local
reference (US3 acceptance).

## Plumbing done (2026-12-13)

Fork commit `ff6410beb`:

- `engine/include/strata/prefill/prefill.hpp` — forward declaration of
  `strata::core::RemoteExperts` and
  `bool set_remote_helpers(std::vector<core::RemoteExperts*> helpers, std::string& err);`
- `engine/src/prefill/prefill.cpp` — `Impl::remote_helpers` and the setter (stores the
  helpers for the walk's relay branch; the fused path does not read them yet);
- `engine/src/program/generate.cpp` — `arm_prompt_helpers` now passes
  `drive.d.remote[0..remote_count)` into the prefill object.

Build and equivalence:

```text
151/151 targets, build-sm75/strata sha256 306f5a1330b162ae9ee21eafe2ba70d599a96d73171fe25ecabb0f8d54d0f279
prompt  : 1 2 3
output  : 4 5 6 363 2 9 10 4838 1665 15 16 17 18 19 20 21
```

The decode output is unchanged. What remains is the branch itself inside `lm_experts`, using
the documented input side (`ids_h` / `w_h` / `cnt` / `off` / `uniq` / `resident`) and output
side (the group's `moe_scatter_add` into `lb.acc`), followed by the US3 acceptance run.

## The located seam is not the active prefill walk (2026-12-13)

With the helpers plumbed into `Prefill` (fork `ff6410beb`), a diagnostic was added at the top
of `lm_experts` that prints whenever the relay is requested and the layer matches. In a real
block-protocol run it **never fired**:

```text
NDNSF EP pf-diag occurrences: 0
token_match: [True]
```

So `Prefill::run_layer_major` — the walk whose `lm_experts` lambda was identified as the seam —
is **not** the walk this configuration uses for prefill; the prompt goes through a different
prefill path. The decode side still works (tokens match), so nothing regressed.

The diagnostic was removed again; the fork stays at `ff6410beb` (plumbing only).

**Next step**: identify which prefill walk actually runs for this configuration (the call at
`prefill.cpp:10703` chooses `run_layer_major` conditionally), and place the relay branch in
that walk's per-layer expert step instead.

## The active prefill walk is `run_impl` (2026-12-13)

`engine/src/prefill/prefill.cpp`:

```cpp
if (lm_prepare_chain(n, why) > 0) {          // the layer-major walk, only when its chain prepares
    ...
    bool ok = run_layer_major(tokens, n, pos0, err);
    ...
}
...
const bool body_ok = run_impl(tokens, n, pos0, err);   // the default chunked walk
```

`run_layer_major` is gated by `lm_prepare_chain(n, why) > 0` and the walk logs when it turns
prompts down; in this configuration it stays off, so **prefill runs through `run_impl`**.

**Therefore the relay branch belongs in `run_impl`'s per-layer expert step**, not in
`lm_experts`. The model still applies: pick two experts with the relay predicate, take their
entries' de-duplicated rows, dispatch one block through the verified `RemoteExperts` block
job, and scatter the returned `[expert][row]` contributions with the same accumulation the
walk uses for its own groups. The helpers are already plumbed into `Prefill`
(fork `ff6410beb`).

No repository change in this round; the fork stays at `ff6410beb`.

## Anchors inside `run_impl` (2026-12-13)

`engine/src/prefill/prefill.cpp`:

```cpp
bool Prefill::run_impl(const int64_t* tokens, int64_t n, int64_t pos0, std::string& err) {   // :4458
  ...
  for (int64_t l = layer; l < LE; ++l) {                                                       // ~:4904  the layer loop
    ...
    const bool kva_layer = ...;                                                                // ~:5355
    const bool kva_moe_only = kva_layer && kva.skip == KvaConfig::Skip::Moe;
    ...
    bool moe_combine_deferred = false;                                                        // ~:5464
```

So the relay branch goes inside that layer loop, at the point where the layer's MoE experts are
selected and combined. The helpers are already available as `m.remote_helpers`
(fork `ff6410beb`).

The next read has to establish, for this walk: where the layer's routed ids and weights are
available, how a group's rows are accumulated, and where a relay-owned expert's entries must be
excluded from the local compute. The block job itself (`RemoteExperts`, fork `56d86dbb1`) is
unchanged and already verified.

No repository change in this round; the fork stays at `ff6410beb`.

## `run_impl` delegates the MoE half (2026-12-13)

Scanning `run_impl` (`:4458` … ~`:6200`) finds no `moe_scatter_add`, no `ids_h` and no
routed-id array; the only MoE mentions in the layer loop are bookkeeping:

```cpp
bool moe_combine_deferred = false;                 // :5463
if (kva_moe_only && half == 1) { ... }             // :5465  KVA moe-skip
if (!kva_state_only) { ... }                       // :5685  "the out projection feeds only the residual write and the MoE half"
break;   // state advanced: no gated residual write, no MoE half of this layer   // :5704
```

So the layer's expert computation is **delegated** out of this loop (the walk calls into the
MoE kernels/expert source for the layer's half), and the relay branch has to be placed at
that delegation point rather than in `run_impl` itself.

**Next step**: find the function that performs one layer's MoE half for this walk (the call
that consumes the layer's routed ids and writes the accumulation), and put the relay branch
there. The helpers are available as `m.remote_helpers` (fork `ff6410beb`); the block job is
`RemoteExperts` (fork `56d86dbb1`).

No repository change in this round; the fork stays at `ff6410beb`.

## Anchor: the routed ids and weights in `run_impl` (2026-12-13)

`engine/src/prefill/prefill.cpp`, inside `run_impl`'s layer loop:

```cpp
// :6097  "the routed ids + weights (and for the layers in STRATA_DBG_FEAT_LAYERS the
//         router-input hidden state, bf16)"
// :6157  "Run m.sg first while m.mixed_bf is still warm in L2 from gr_upmix + router"
// :6184  "Only the router needs to finish before readback. Queue the shared expert afterwards"
// :6195  const strata::kernels::cpu::ExpertLayout& lay = strata::kernels::cpu::expert_layout();
```

So the layer's routed ids and weights are read back around `:6097`, and the expert work that
follows is issued through `m` (the walk's own member functions) rather than a free function,
which is why a name search for `moe_*`/`expert_*` calls did not find it.

**Next step**: read `:6090`–`:6260` to see how the routed entries are turned into expert work
and where the results are accumulated; that is where the relay branch goes. The helpers are in
`m.remote_helpers` (fork `ff6410beb`) and the block job is `RemoteExperts` (fork `56d86dbb1`).

No repository change in this round; the fork stays at `ff6410beb`.

## Router output anchor in `run_impl` (2026-12-13)

```cpp
// engine/src/prefill/prefill.cpp, run_impl layer loop
pt.mark(kPfRouter, cs);
if (!bf16_proj(m.gemm, wr, m.mixed_bf, m.logits, T, v.name("ffn_gate_inp.weight"), err, 0, m.mixed_bf_lo)) return false;
...
route(m.logits, m.ids, m.w, T, m.g->n_expert, m.cs);      // ~:6095
```

So for this walk the layer's routing lands in **`m.ids` and `m.w` on the device** (T × K
entries), and the MoE input rows are `m.mixed` / `m.mixed_bf`. A relay branch for
`l == relay.layer` therefore:

1. copies `m.ids` / `m.w` for the chunk to the host (T × K entries);
2. picks two experts with the relay predicate and collects their entries' de-duplicated rows;
3. builds the block from those rows of `m.mixed` / `m.mixed_bf`;
4. dispatches it through the verified `RemoteExperts` block job and scatters the returned
   `[expert][row]` contributions with the walk's own accumulation, while excluding those two
   experts from the local MoE work that follows.

The remaining unknown is the accumulation call that follows `:6157`/`:6184` (the shared expert
and the expert work issued through `m`); the next read is `:6157`–`:6260`.

No repository change in this round; the fork stays at `ff6410beb`.

## After the router: shared expert, then the fused/streamed expert paths (2026-12-13)

```cpp
// prefill.cpp, run_impl layer loop, after route(m.logits, m.ids, m.w, ...)
auto shared_expert = [&]() -> bool { ... };                       // ~:6158
// "Only the router needs to finish before readback. Queue the shared expert afterwards
//  so it can overlap CPU grouping and the routed-only path's initial expert uploads."
if (!defer_shared && !shared_expert()) return false;
// "#136: STRATA_PF_FUSED=1 - the Q2_0 pack's experts on the fused int8 kernels (moe_fused.hpp),
//  grouped on the GPU: no host sync. Only where every expert's place is known before the routing -
//  the streamed walk, in which every non-resident expert of the layer comes through the ring in id order"
const strata::kernels::cpu::ExpertLayout& lay = strata::kernels::cpu::expert_layout();   // ~:6195
```

So the routed experts are handled by the **streamed walk** after the shared expert, with the
fused int8 kernels when `STRATA_PF_FUSED=1`. The relay branch has to sit at the start of that
routed-expert handling: read `m.ids` / `m.w` back, choose the two experts, dispatch the block
through the verified `RemoteExperts` job, exclude those two experts from the streamed work,
and accumulate the returned contributions the way the walk accumulates a group's rows.

**Scale note**: this is a change inside the engine's streamed prefill walk, whose grouped
expert handling has several kernel paths; it is the last piece of US3 and is larger than the
block frame, the block job and the plumbing that are already done and verified.

No repository change in this round; the fork stays at `ff6410beb`.
