# Spec 285 T05 — code-aware audit of the measured candidate path

Date: 2026-12-13, branch `spec285` at `a0693d5be`. Read-only audit; no production change
is proposed here.

## Scope

The audit covers the path that produced the T02 measurements:

- NDNSF Core `ServiceProvider` manifest-authenticated exact read (unchanged);
- NDNSF-DI `NdnsfCollaborationDependencyIo` (unchanged);
- the tracked probe `tests/integration-tests/exact-tensor-transport.t.cpp`
  (`Spec282SparseExpertTransport/SparseMoeDispatchAndReturnReuseProtectedExactTransport`);
- the tracked relay hook `Experiments/qwen4-ep/ndnsf-ep-relay.hpp` inside the isolated Strata
  candidate;
- the tracked harness `run-real-ep.py`, `benchmark.py`, `make-ep-config.py`,
  `run-paired-boots.sh`, and the frozen workload `reference-4096-512.json`.

No production C++ changed in this Spec: the two Core issuance attempts were reverted and the
tree matches `Experimental@e7e97749a` plus the tracked experiment files.

## Coverage matrix

| Lane | Status | Files / symbols | Query or check | Findings |
| --- | --- | --- | --- | --- |
| `production entry/callers` | covered | `ServiceProvider.cpp:7719` `startVerifiedManifestAuthenticatedExactData`; `NdnsfCollaborationDependencyIo.cpp` manifest read; probe case `exact-tensor-transport.t.cpp:3929` | `grep -n startVerifiedManifestAuthenticatedExactData`; ran the probe selector | Production manifest read and DI fetch are the paths the probe drives; no production EP role exists (spec assumption) |
| `implementation and wire` | covered | `ManifestProgress::allowVerifiedMembers`, `ExactDataCongestionWindow::INITIAL_WINDOW`, `ndnsf-ep-relay.hpp` fixed-size row protocol | source read; wire capture `peer-udp.txt`; `NDNSF_EXACT_DATA_WINDOW` records | Two serial round trips per direction are the current contract; the relay carries one row and two experts per exchange |
| `test/harness/oracle` | covered | `Spec282SparseExpertTransport` (5 cases), `benchmark.py` token check against `reference-4096-512.json` (`97baef5a…`), probe per-row literal oracle | `./build/exact-tensor-transport --run_test='Spec282SparseExpertTransport/*'` → `No errors detected`; every measured round `token_match=true`, `tokens_sha256 fc6fa3b4…` | Oracle is independent of the candidate binary and covers all 512 tokens per round |
| `build/source closure` | covered | Waf `exact-tensor-transport`; `Experiments/qwen4-ep/build-strata-ep.sh`; `prepare-qwen4-35b-a3b-gguf.py`; `prepare-cuda-toolkit.py`; `wscript` `asset_tools` | `./waf build --targets=exact-tensor-transport`; tracked scripts ran end to end; `git status` clean | Candidate binary `667f2ac8…`; weights and toolkit digest-verified; trunk `2d1d1cd5…` matches the sealed profile |
| `migration/evidence` | covered | `evidence/T01-readiness.md`, `T02-us1-baseline.md`, `T03-hotspot.md`, `T04-prefill-feasibility.md` | read; digests cross-checked against run receipts | No production behaviour change, so no migration; evidence records the first failure boundaries of both reverted attempts |

## Findings

1. **Process gap (P2)** — the US1 measurements in T02 were taken before this audit record
   existed, while FR-012 requires the audit before formal validation. The candidate identity
   is unchanged since those runs (`667f2ac8…`, same profile digests, same frozen workload), so
   the measurements remain valid, but the ordering was wrong and is recorded here rather than
   silently corrected.
2. **Scope limit (P3, already in the spec)** — the measured path is production protected
   transport plus an isolated backend hook plus a test bridge. It is not production EP role
   admission and must not be reported as such.
3. **Contract limit (P2)** — SC-004's "at most one serial NDN round trip per direction"
   cannot be met without changing a contract a tracked fixture asserts explicitly
   ("DI must never request a source beyond that count"). Both attempts to change issuance
   order were reverted.

## Static gate

No production change is pending, so there is nothing to release. The tracked experiment
files are registered in `wscript` `asset_tools` and committed; the only open work is the
external fork for T04.

## Cleanup (2026-12-13)

Removed through an explicit allowlist after the measurements were archived in
`evidence/T01-readiness.md`, `T02-us1-baseline.md` and `T03-hotspot.md`:

| Path | Size | Reason |
| --- | ---: | --- |
| `/tmp/spec285-ep-run`, `/tmp/spec285-ep-trace`, `/tmp/spec285-plain`, `/tmp/spec285-plain2`, `/tmp/spec285-pairs`, `/tmp/spec285-baseline` | ~37 MB | run roots; summaries, wire counts and decomposition already recorded |
| `/tmp/strata-upstream-probe` | 14 MB | partial clone used to confirm the pinned commit exists upstream |
| `/home/ndn/cuda-12.8-archives` | 1.2 GB | redistributable download cache; `prepare-cuda-toolkit.py` re-downloads and re-verifies |

Retained, with reason and retirement condition:

| Path | Size | Why it stays | Retire when |
| --- | ---: | --- | --- |
| `/home/ndn/models/qwen4-35b-a3b` | 30 GB | declared cache root for the sealed weights | end of Spec 285, by allowlist |
| `/home/ndn/ndnsf-qwen4-local/spec285-profile` | 20 GB | `trunk.gguf` + regenerated pack; the current reusable candidate input | after the fork-based candidate replaces it |
| `/home/ndn/cuda-12.8` | 3.2 GB | toolchain used by the tracked build script | when the host no longer builds the Strata candidate |
| `/home/ndn/ndnsf-qwen4-local/spec285-strata` | 444 MB | build tree holding the measured binary `667f2ac8…` | after the fork branch is built and re-measured |
| `/home/ndn/ndnsf-qwen4-local/spec285-strata-fork` | 365 MB | fork-ready branch `spec285-ep` @ `a0fd35c9e` | after it is pushed to the fork |

Free space after cleanup: 42 GB on `/`.

## T04 state at the time of this audit (2026-12-13)

Verified on the measured candidate path:

| Piece | Evidence |
| --- | --- |
| Block frame (16-byte header, ids, values) on both sides | `0331a8843`, 3 focused cases, EP regression clean |
| Probe block exchange over two real NFDs (2 experts x 3 rows) | `cd8225765`, self-driven run, admitted bytes echoed both ways |
| Engine block job (complete expert groups, full expert x row grid, scatter) | fork `56d86dbb1`, 444 blocks posted, tokens bit-identical to the frozen reference |
| End-to-end block protocol with the real 35B candidate | decode rounds 45.94 / 50.81 tok/s, `token_match true`, `fc6fa3b4183a3b69…` |

Not done: the fused prefill path never reaches the helper, so US3's prefill acceptance has not
run. The route is decided (plumb the verified `RemoteExperts` block job into `Prefill` and add
the branch in `lm_experts`, using the documented input and output sides); the `PeerExperts`
route needs a second GPU and cannot run on this single-card host.

The audit's scope limit therefore stands: the measured path is production protected transport
plus an isolated backend hook plus a test bridge, and it covers decode, not prefill.
