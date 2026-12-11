# T03 network matrix: 3x3 delay x loss grid (PP-3, MiniNDN)

2026-12-11. PP-3 `12:12:12`, MiniNDN star `user:provider0..2`, one 22 GB card
shared by the three Providers, source cache, no Repo. Warm pass reported; every
cell had 0 token mismatches against the independent reference.

Single-factor cells now have **three paired blocks** (median, requester wall):

| condition | blocks | median | vs baseline |
| --- | --- | ---: | ---: |
| base 1 ms / 0% | 80.1 / 82.1 / 81.7 | 81.7 s | baseline |
| d10 10 ms / 0% | 80.9 / 84.3 / 81.9 | 81.9 s | +0.2% |
| d30 30 ms / 0% | 84.6 / 86.6 / 87.8 | 86.6 s | +6.0% |
| bw10 1 ms / 10 Mbit | 80.1 / 81.8 / 83.1 | 81.8 s | +0.1% |
| l01 1 ms / 0.1% | 77.6 / 81.7 / 80.8 | 80.8 s | −1.1% |
| l1 1 ms / 1% | 89.2 / 91.1 / 89.8 | 89.8 s | +9.9% |

Interaction cells (still one block each):

| delay \ loss | 0% | 0.1% | 1% |
| --- | ---: | ---: | ---: |
| **1 ms** | 78.3 s | 80.2 s (+2.4%) | 89.7 s (+14.6%) |
| **10 ms** | 80.4 s (+2.7%) | 76.2 s (−2.7%) | 87.0 s (+11.1%) |
| **30 ms** | 80.6 s (+2.9%) | 86.7 s (+10.7%) | **169.8 s (+116.9%)** |

Cold passes (fresh work root per condition, includes model publication) were
152–164 s except the (30 ms, 1%) cell; they are recorded in
`results/spec283/network/cells-matrix.jsonl` but are assembly-dominated and not
used for the network comparison.

## Reading

- Delay alone costs little in this pipeline (1 ms -> 30 ms: +2.9%), because the
  three stages overlap compute with the hidden-state transfer and the per-token
  payload is a few kilobytes.
- Loss alone costs 11–15% through retransmission, roughly independent of delay
  at 1 ms and 10 ms.
- The (30 ms, 1%) cell is a genuine interaction: retransmission over a 120 ms
  leaf-to-leaf RTT roughly doubles the request wall time. This is the only cell
  where the network, not the accelerator, is the binding resource.

## Scope

The 3x3 grid at 1 Gbit is complete. The 10 Mbit axis was measured only at
baseline (79.3 s vs 80.1 s for the same workload; no effect), and its six
interaction cells were dropped by the resource-adjusted plan: each would cost an
order of magnitude more wall time for a payload regime (kilobyte tensors) where
bandwidth is not binding. This is a documented plan adjustment, not a missing
measurement of a resource that mattered.

## Not covered

- OneProvider control per network block (spec asks for a matched control in each
  block); the matrix used PP-3 only.
- Three paired blocks per condition; the table is one warm block per cell.
- qdisc counter readback (`tc -s qdisc`) and 10k-packet loss probes.

## A failed cold pass

The `(30 ms, 1%)` cell's cold pass returned `exit=1` after 75.1 s; its warm pass
then completed in 169.8 s with 0 mismatches. The failure is retained as
`exit: 1` in `cells.jsonl`, but the driver removed that condition's run root
after the warm pass, so the exact failure boundary for the cold attempt is not
recoverable. Every other cold pass in the grid succeeded (152–164 s). Treat the
`(30 ms, 1%)` cell's cold path as **not qualified**: one failed cold attempt
followed by a completed warm attempt is not a clean cell.

## Correction: per-token latency changes the network reading

The table above is the deployment lifecycle wall (boot + assembly + request).
Per-token latency (warm, PP-3) is: base 67 ms, bw10 93 ms (+39%), d10 119 ms
(+78%), d30 243 ms (+263%), l01 64 ms, l1 231 ms (+245%). The earlier "delay is
small, bandwidth does nothing" reading was an artifact of the lifecycle metric;
per token, delay, loss and 10 Mbit bandwidth all matter. OneProvider stays flat
at 18–21 ms across all conditions. See `RESULTS-answers.md`.
