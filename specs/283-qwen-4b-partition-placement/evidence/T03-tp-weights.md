# TP weight variants (natural placement, one warm block each)

2026-12-11. Single 32/32 request, TP sharding, natural placement on two 22 GB
cards (K=2 one Provider per GPU, K=3 as 2+1, K=4 as 2+2). Every run completed
with 0 token mismatches against the unfused reference.

| variant | weights | warm wall | equal-split baseline | delta |
| --- | --- | ---: | ---: | ---: |
| TP-2 equal | `1:1` | 105.1 s | — | — |
| TP-2 | `1:2` | 107.2 s | 105.1 s | +2.0% |
| TP-2 | `1:3` | 108.3 s | 105.1 s | +3.0% |
| TP-3 equal | `1:1:1` | 112.3 s | — | — |
| TP-3 | `1:2:1` | 114.7 s | 112.3 s | +2.1% |
| TP-3 | `1:3:1` | 115.6 s | 112.3 s | +2.9% |
| TP-3 | `1:1:2` | 115.0 s | 112.3 s | +2.4% |
| TP-3 | `3:3:2` | 113.5 s | 112.3 s | +1.1% |
| TP-4 equal | `1:1:1:1` | 123.5 s | — | — |
| TP-4 | `1:1:1:2` | 123.0 s | 123.5 s | −0.4% |

## Reading

Unequal TP weighting does not improve a single request: every skewed split is
1–3% slower than the equal split, and the `3:3:2` variant (the actual KV-head
allocation of a `1:1:1` request) is the best of the skewed ones but still no
better than `1:1:1`. At K=4 the last-rank bias is within noise (−0.4%).

This is consistent with the RQ1 story: the cost of TP is the per-token
collective, and re-balancing shards does not reduce the number of collective
rounds. Weight tuning is therefore not a lever for single-request latency at
this model size; it may matter for memory fit, which is the separate capacity
question.

## Correction: per-token latency

The warm walls above are deployment lifecycles. Per-token (warm, turn 0):
TP-2 equal 431 ms, `1:2` 460 ms, `1:3` 450 ms; TP-3 equal 525 ms, `1:2:1` 502 ms,
`1:3:1` 504 ms, `1:1:2` 521 ms, `3:3:2` 514 ms; TP-4 equal 606 ms, `1:1:1:2`
585 ms. The "unequal weighting is slightly worse" conclusion holds, and the
absolute gap is small compared with the 20–30× TP-vs-OneProvider gap.
