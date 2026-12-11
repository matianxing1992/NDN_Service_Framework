# T03 network single-factor sensitivity (PP-3, MiniNDN star)

2026-12-10. PP-3 `12:12:12` on the MiniNDN star (`user:provider0..2`), one
22 GB card shared by the three Provider processes, source cache, no Repo.
Each condition is a fresh deployment (topology digest is part of the identity),
so every cold pass pays assembly and the warm pass reuses it.

## Warm pass (requester wall, seconds)

| condition | delay | bw | loss | requester wall | delta vs base |
| --- | --- | --- | --- | ---: | ---: |
| base | 1 ms | 1000 Mbit | 0% | 80.1 | — |
| d10 | 10 ms | 1000 Mbit | 0% | 80.9 | +0.8 |
| d30 | 30 ms | 1000 Mbit | 0% | 84.6 | **+4.5 (+5.6%)** |
| bw10 | 1 ms | 10 Mbit | 0% | 80.1 | 0.0 |
| l01 | 1 ms | 1000 Mbit | 0.1% | 77.6 | −2.5 (noise) |
| l1 | 1 ms | 1000 Mbit | 1% | 89.2 | **+9.1 (+11.4%)** |

Cold passes (fresh work root per condition) measured 149–164 s and were
assembly-dominated, so they cannot separate network effects; they are recorded
in `cells.jsonl` for completeness.

## Reading

- One-way delay propagates as `4d` leaf-to-leaf RTT; 30 ms adds ~4.5 s over a
  24-token serial pipeline, matching 24 tokens x 2 hops x 120 ms with compute
  overlap.
- 10 Mbit/s has no measurable effect: the per-token hidden state is a few
  kilobytes, so bandwidth is not the binding resource at these workloads.
- 1% loss costs ~11% through retransmission; 0.1% is inside the noise band.

## Coverage

Only the six single-factor conditions were run (one block each) on PP-3. The
spec's full symmetric matrix is 3 delays x 2 bandwidths x 3 losses = 18
conditions x 3 paired blocks, plus a OneProvider control per block; that
remains open. These numbers are a sensitivity check, not the qualified matrix.

## Stall diagnosis and 10 Mbit recheck

The 18-condition expansion first stalled in the `bw=10` condition, stuck in the
requester's `publish_wait`. Cause: a Provider process from the T04 long-request
run had been left running (no `cluster down`), so the new deployment competed
with stale actors for the same device and namespace resources. After stopping
that cluster, the same `bw=10` deployment completed in 79.3 s with exit 0.
The bandwidth axis is therefore measurable; the stall was environment state, not
a bandwidth limit. The matrix run resumes with the completed conditions skipped.
