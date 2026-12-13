# Spec 285 T03 — bounded source check: where the two serial round trips come from

Date: 2026-12-13, branch `spec285`. Read-only source inspection plus the T02 wire capture.
No code change yet.

## Observed behaviour (T02 EP-2 run)

`peer-udp.txt` from the US1 EP-2 run shows the same shape for every exchange, for example
the return direction:

```text
192.0.2.2 > 192.0.2.1  len 264    Interest (manifest root)
192.0.2.1 > 192.0.2.2  len 974    Data     (manifest root)
192.0.2.2 > 192.0.2.1  len 297    Interest (segment)
192.0.2.2 > 192.0.2.1  len 297    Interest (segment)
192.0.2.1 > 192.0.2.2  len 7487   Data     (segment, fragmented)
192.0.2.1 > 192.0.2.2  len 1807   Data     (segment)
```

One Interest, one Data, then the remaining Interests, then their Data: **two serial round
trips per direction**, which is exactly what SC-004 forbids and what the historical
baseline recorded (dispatch 3/3, return 4/4).

## Source owner

`ndn-service-framework/ServiceProvider.cpp`, batch fetch state setup:

```cpp
state->initialWindowSize = state->manifest ? 1 : state->congestion.size();
state->activeSlots = state->initialWindowSize;
```

`startVerifiedManifestAuthenticatedExactData` (same file, ~line 7719) already builds one
name batch — root, manifest pages and every source segment — and passes it to
`startCollaborationSignedExactDataBatch`. The names are therefore known and authorized
before the first Interest; only the **initial window of 1** makes the fetch serial.

The DI caller does not limit it either:
`NdnsfCollaborationDependencyIo.cpp` passes
`window = max(1, min(capability().maxInflightBytes, 64 MiB) / MAX_NDN_PACKET_SIZE)`,
which is far above the 3–4 names of one EP exchange.

## Hypothesis to test in T03

Start a manifest read with a window that covers the sealed name batch instead of 1, so
root, pages and segments are outstanding together. Admission must stay unchanged: segment
Data is still only admitted through the authenticated root
(`state->manifest->verifier`, `manifestCurrent`), and bounded discovery keeps reserving the
sealed upper bound.

Expected effect: one round trip per direction disappears. With ~222 exchanges per 512-token
round and a historical paired round trip P50 of about 4.9 ms, removing one round trip per
direction is the largest single contributor to the measured 87.2 % decode ratio.

## Why the window is 1

`ndn-service-framework/exact-data-congestion-window.hpp` starts at
`INITIAL_WINDOW = 16` (`m_cwnd = min(16, limit)`), so the controller itself is not the
limit. The manifest path overrides it:

```cpp
state->initialWindowSize = state->manifest ? 1 : state->congestion.size();
state->activeSlots = state->initialWindowSize;
state->nextToIssue = state->initialWindowSize;
```

`refill` then issues slots while `activeSlots < congestion.size()`, so after the root Data
arrives the window opens to 2 and the remaining segment Interests go out together — exactly
the captured pattern. The batch size for one EP exchange is 3 (dispatch) or 4 (return)
names, far below the controller's 16.

`startVerifiedManifestAuthenticatedExactData` passes an empty `optionalSlots` list, and
admission of segment Data stays behind `state->manifest->verifier` / `manifestCurrent`, so
a wider initial window changes when Interests are sent, not what is admitted.

## The real gate is admission, not only the window

Widening `initialWindowSize` is **not sufficient**. The manifest state machine only makes
reserved members issuable after the root is verified:

```cpp
// ManifestProgress
void allowVerifiedMembers() {
  if (!verifier) return;
  if (verifier->pageCount() == 0) allowSources(0, verifier->sourceCount());
  else for (std::size_t i = 1; i < 1 + verifier->pageCount(); ++i) ready.push_back(i);
}
```

and on the root slot settling:

```cpp
if (index == 0) {
  manifest->rootSettled = true;
  manifest->root.set_value(std::move(content));
  rootReadable = true;
  if (!manifest->read.deferSourceAdmission) {
    manifest->resumed = true;
    manifest->allowVerifiedMembers();
  }
}
```

`allowSources` pushes the source slot indices into `ready`, and `refill` issues them. The
comment in `allowVerifiedMembers` states the policy: "Reserved pages and sources retain
their fixed slot offsets; an unused tail is never issued." So the second round trip is
caused by **admission-gated issuance**, not by the congestion window alone.

`ExactManifestRead` already carries `deferSourceAdmission`, and the deferred path at
~line 15440 re-checks `expectedActualSources` before resuming, so an external owner can
decide when verified members become issuable.

## Completion accounting for a bounded read

When the root verifies and the geometry is dynamic, the state recomputes what is still
required:

```cpp
if (dynamic) {
  // The root is still outstanding. Count it once here; its completion consumes one.
  state->remaining = 1 + pageCount + sourceCount;
  state->networkRemaining = state->remaining;
}
```

and the result is assembled only from the verified range:

```cpp
const auto first = manifest && !state->strict ? manifest->firstSource() : 0;
const auto last  = manifest && !state->strict && manifest->verifier
    ? manifest->firstSource() + manifest->verifier->sourceCount() : state->content.size();
```

Two consequences for a speculative design:

1. The recomputation assumes no member has completed yet ("The root is still outstanding").
   If reserved members are issued together with the root, some may already be complete when
   the root verifies, so the recomputation must subtract the already-completed verified
   members instead of resetting the counter.
2. A reserved tail beyond `verifier->sourceCount()` must be cancelled and must not block
   completion; the result assembly already ignores it, but `remaining` must not wait for it.

## Open questions for the design binding

1. **Chosen direction**: issue the reserved members together with the root (bounded by the
   sealed upper bound and `maxOutstanding`), keep admission unchanged — each Data is still
   validated individually and the result is still assembled only from the verified root's
   range — and fix the two accounting points above.
2. `inlineFirstSegment` alone does not reach one round trip: the EP payload needs two
   (dispatch) or three (return) segments, so the remaining Interests must be outstanding
   together with the root anyway.
3. Which C++ selector proves the new behaviour without a 35B run, and which negative cases
   (missing root, wrong producer, over-geometry, late/duplicate Data, tail beyond the
   verified count) must still fail.

## First implementation attempt (2026-12-13, reverted)

A minimal Core change was tried and reverted the same day.

**Change**: `state->initialWindowSize = state->congestion.size()` for manifest reads
(dropping the `? 1 :` special case), a new `ManifestProgress::issuedMembers` guard so
`allowSources` / `allowVerifiedMembers` never re-issue a slot already sent with the root,
and a dynamic-geometry recomputation that counts only outstanding verified members and
marks the unused reserved tail completed.

**Result**: the tracked EP selector regressed.

| Variant | `Spec282SparseExpertTransport/*` |
| --- | --- |
| baseline (unchanged Core) | 5/5 pass |
| change + tail Interest cancellation | 1 failure: memory access violation in `SelectedProvidersRouteOptionalExpertBatches` |
| change without tail Interest cancellation | 2 failures |
| reverted | 5/5 pass |

`Spec181ExactTensorTransport/*` also failed (3 failures) under the changed Core.

**First failure boundary**: the tracked fixtures encode the current wire policy — reserved
members are issued only after the verified root — so widening issuance changes observable
behaviour they assert, and cancelling a tail Interest from the root-validation callback
crashed. The change was reverted; the tree is back to the verified state.

**What this revises in the static check**: the optimization cannot be a pure window change.
Before another attempt, the two failing fixtures must be read to see exactly which property
they assert (no Interest for an unlisted member, root-first ordering, or an in-flight
assumption), and the design must either scope speculation to the geometry where the whole
reserved batch is required, or update those fixtures deliberately as part of the behaviour
change with the invariants from FR-004 re-checked.

## Second attempt: scoped to sealed (static) geometry (2026-12-13, reverted)

The bounded fixture states the contract explicitly: "The authenticated root supplies the
actual count ... DI must never request a source beyond that count even though the signed cap
is larger." So speculation was scoped to *sealed* geometry only
(`ManifestProgress::dynamicGeometry() == false` → whole batch issued with the root; dynamic
geometry keeps the root-first window of 1).

**Result**: still a regression.

| Selector | Outcome |
| --- | --- |
| `Spec282SparseExpertTransport/SelectedProvidersRouteOptionalExpertBatches` | memory access violation |
| `Spec181ExactTensorTransport/ManifestTensorUsesProvenDigestNamesAndReplaysOriginals` | critical check `heldManifestMember` failed |
| `Spec181ExactTensorTransport/CancellingParkedManifestMembersCompletesOnce` | SIGSEGV |

Reverted; the tree is back to the verified state (5/5 EP cases pass).

**What this revises**: even for sealed geometry the manifest path assumes members are issued
only after the root — parked members (`heldManifestMember`) and the cancellation path for
parked manifest members both break. Changing the issuance order is therefore a Core-level
behaviour change with parking, cancellation and recovery consequences, not a window tweak.

## Next step chosen

SC-005 requires the remaining gap to be decomposed before an optimization is selected. The
measured gap is 18.80 ms/token (EP-2) against 16.40 ms/token (all-local), i.e. 2.40 ms/token,
with about 0.43 exchanges per token. A traced EP run (`run-real-ep.py --trace`) is needed to
attribute that gap between NDN round trips, wait, exchanges per token and same-card
contention, because the two roles share one GPU here. Only then does it become clear whether
the wire (two round trips per direction) or the engine-side in-layer blocking dominates.

## Gap decomposition from a traced EP run (SC-005 input)

`run-real-ep.py --trace` on the same candidate, 444 exchanges over two rounds, tokens
matched. Traced round 2 decode was 52.03 tok/s (tracing overhead; the untraced paired
baseline is 53.20 against 60.99 all-local).

`NDNSF_DI_DEPENDENCY_FETCH_PHASE` records, medians:

| Direction | segments | manifest fetch | segment fetch | total |
| --- | ---: | ---: | ---: | ---: |
| dispatch | 2 | 1178.5 µs | 790.0 µs | 1958.0 µs |
| return | 3 | 1330.5 µs | 941.5 µs | 2273.5 µs |

Per exchange that is about **4.23 ms**, of which **2.51 ms (59 %) is the manifest-root
round trip** and 1.73 ms the segment round trip. At 0.43 exchanges per token the NDN
exchange accounts for about **1.83 ms of the measured 2.40 ms/token gap**; the remainder
is same-card contention and in-layer blocking, which this single-GPU setup cannot separate.

Two consequences:

1. The root round trip is the largest single term. It is a small object (972 control wire
   bytes), so its cost is producer-side work plus RTT, not payload size.
2. Removing the second round trip would save at most the segment term (about 1.73 ms per
   exchange, roughly 0.75 ms/token, which would move the ratio from 87 % to about 93 %).
   That path is the Core issuance change that both attempts showed to be unsafe without a
   deeper redesign of parking and cancellation.

The next candidate that does not touch the consumer's issuance contract is producer-side:
make the manifest root available before the consumer asks, so the root round trip shrinks to
the transport RTT. This must be measured before it is built.

## Where the root round trip actually goes (2026-12-13)

`ServiceProvider::CollaborationContext::publishManifestAuthenticatedExactData` prepares and
commits **all** packets — root, pages and every segment — in one call, so the producer side
has the root in its cache before the consumer asks. The 1178–1330 µs root fetch is therefore
not producer production time; it is transport RTT plus the consumer-side manifest
certificate validation (`manifest_certificate_validations=1`,
`manifest_hash_verified_members=2/3` in the same record).

`NDNSF_EXACT_DATA_WINDOW` reports `peak_inflight=2` for a dispatch fetch of three names, which
matches the two-round shape: root alone, then the two segments together.

**Open measurement**: split the root fetch into transport and validation. If validation
dominates, the optimization target is the consumer-side certificate/member verification cost
rather than the wire, and the two Core issuance attempts were aimed at the wrong term.

## Full per-exchange decomposition (2026-12-13, traced run)

Wire capture (`peer-udp.txt`, 6216 packets) gives the on-wire Interest→Data interval:

| Pair type | n | median | p25 | p75 |
| --- | ---: | ---: | ---: | ---: |
| main Interest → remote Data | 1332 | 285 µs | 221 µs | 427 µs |
| remote Interest → main Data | 1332 | 288 µs | 261 µs | 416 µs |

`NDNSF_EXACT_DATA_WINDOW` for a dispatch fetch: `initial=1 limit=39 peak_inflight=2
peak_cwnd=19 losses=0 status=complete` — the window starts at one slot and the two segments
then travel together, exactly the two-round shape.

Combining the three independent measurements for one exchange:

| Term | Dispatch | Return | Per exchange |
| --- | ---: | ---: | ---: |
| DI fetch (root + segments) | 1958 µs | 2274 µs | 4232 µs |
| probe-side wall | 3041 µs | 3068 µs | 6109 µs |
| publish + relay (wall − fetch) | 1083 µs | 794 µs | 1877 µs |
| transport inside the fetch (≈2 round trips × ~0.29 ms) | ~580 µs | ~580 µs | ~1160 µs |
| consumer-side work inside the fetch | ~1378 µs | ~1694 µs | ~3072 µs |

So of roughly 6.1 ms per exchange:

- **~3.07 ms (50 %) is consumer-side work inside the fetch** — manifest certificate
  validation plus member verification and reconstruction;
- **~1.88 ms (31 %) is publish-side sealing plus relay handling**;
- **~1.16 ms (19 %) is transport**.

At 0.43 exchanges per token this is about 2.6 ms/token against the measured 2.40 ms/token
gap, so the exchange explains the whole gap.

**This redirects T03.** The two Core issuance attempts targeted the transport term, which is
the smallest of the three. The dominant terms are consumer-side validation and
producer-side publication, both inside NDNSF-owned C++.

## Corrected attribution of the root fetch (2026-12-13)

The DI work-phase records break one fetch down far better than the earlier inference:

| Phase | n | median |
| --- | ---: | ---: |
| `tensor_manifest_fetch_wait` | 888 | **1249 µs** |
| `tensor_segments_decode_decrypt` | 888 | 80 µs |
| `tensor_segments_collect` | 888 | 27 µs |
| `tensor_manifest_decode_validate` | 888 | 13 µs |
| `tensor_manifest_commitment_validate` | 888 | 13 µs |
| `tensor_reconstruct_validate` | 888 | 12 µs |

Consumer-side validation is therefore only about **145 µs per fetch** — the earlier
"3.07 ms consumer-side" figure was wrong; that time is the wait, not validation.

Aligning the phase records with the wire capture (same clock):

| Term | Median |
| --- | ---: |
| last wire packet → DI phase record | 255 µs |
| Interest → Data on the wire | 285 µs |
| **remaining, before the Interest reaches the wire** | **≈ 709 µs** |

So of a 1249 µs root fetch, roughly **57 % is spent before the Interest is on the wire**,
23 % is the wire round trip and 20 % is delivery after the Data arrives. Validation is
negligible.

**Consequence for T03.** The dominant term is fetch setup and dispatch inside the consumer
process, not the wire and not verification. Two cautions before optimizing it:

1. The EP measurement runs through the tracked test probe (`exact-tensor-transport`), which
   hosts both fixture Providers, the relay sockets and the tensor work in one process. A
   large pre-Interest delay may be that harness's scheduling rather than a production
   property, and the spec already limits conclusions to this path.
2. The next measurement must separate Core batch setup from fixture event-loop scheduling,
   for example by comparing a manifest read with a plain exact-Data read in the same
   fixture. If the delay is the harness, the honest outcome for this candidate is the
   measured ceiling plus the decomposition required by SC-005, not a Core change.

## Is the pre-Interest delay Core or environment? (2026-12-13)

A diagnostic copy of the harness (`/tmp/run-plain-ep.py`, not tracked) ran the same probe
binary over the same two real NFDs **without** the relay sockets, in legacy (sealed) manifest
mode, 8 rows × 8 rounds, while no 35B model was running. Same alignment method:

| Term | EP run (relay + 35B on the same host) | idle probe run (no relay, no model) |
| --- | ---: | ---: |
| phase start → first wire packet | 707 µs | **245 µs** |
| last wire packet → phase end | 255 µs | 378 µs |
| `tensor_manifest_fetch_wait` | 1249 µs | 1082 µs |

The pre-Interest delay is 245 µs when the probe is idle and 707 µs under the EP workload.
Core's fetch setup is therefore not the dominant term: roughly 460 µs of it appears only
when the 35B candidate and the relay run concurrently on this single host.

Caveat: the two runs differ in geometry as well (bounded vs legacy manifest, 1 row vs 8),
so this is an indication, not a controlled A/B. It is consistent with the rest of the
decomposition: the residual gap is host contention in a single-card EP setup.

## T03 conclusion

- Two Core issuance-order changes were attempted and reverted; both broke tracked fixtures
  that encode the bounded-manifest contract and the parked-member/cancellation paths.
- The transport term is only about 19 % of an exchange, and removing the second round trip
  would require changing a contract a tracked fixture asserts explicitly.
- The largest remaining terms are host contention (pre-Interest scheduling growing from
  245 µs to 707 µs under load) and publish-side work, neither of which is an isolated
  NDNSF Core defect.
- Per the spec's own rule, the measured ceiling and this decomposition are recorded instead
  of relaxing the criterion or reducing the remote work: **EP-2 warm decode 53.20 tok/s
  against 60.99 tok/s all-local = 87.2 %**, with SC-002's 90 % not reached on this candidate.
