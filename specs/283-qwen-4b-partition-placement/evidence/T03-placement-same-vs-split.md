# RQ3 placement: same-card vs split across two GPUs

2026-12-11. Host mode, 32/32 workload, PP-3 and PP-4, 0 token mismatches in
every run. "same" pins all Providers to GPU0; "split" assigns PP-3 as 2+1 and
PP-4 as 2+2 across GPU0/GPU1 (`gpu_devices` per Provider).

| layout | placement | blocks (requester wall) | median | vs same-card |
| --- | --- | --- | ---: | ---: |
| PP-3 | same (GPU0 x3) | 76.3 / 77.5 / 80.2 | 77.5 s | baseline |
| PP-3 | split 2+1 | 78.3 / 78.6 / 77.7 | 78.3 s | +1.0% |
| PP-4 | same (GPU0 x4) | 76.6 / 79.3 / 79.5 | 79.3 s | baseline |
| PP-4 | split 2+2 | 79.9 / 80.1 / 79.5 | 79.9 s | +0.8% |

Direct device evidence: during the PP-4 2+2 run, sampled peak memory was
3272 MiB on GPU0 and 3270 MiB on GPU1, so both cards really executed their
assigned stages (the Provider's `device=0` is relative to its
`CUDA_VISIBLE_DEVICES`).

## Reading

For a single serial request, spreading pipeline stages over two cards buys no
latency and costs about 1% (three paired blocks). The value of the second card
is **capacity** — it lets a model that does not fit one device run at all — and
that is a design fact, not a measurement target here. What the experiment
establishes is only the cost side: crossing cards is not a latency optimization
for a single request.


## TP layouts across the two cards (natural placement)

| layout | placement | warm wall | same-card | delta |
| --- | --- | ---: | ---: | ---: |
| TP-2 `1:1` | GPU0+GPU1 | 105.1 s | 103.2 s | +1.8% |
| TP-3 `1:1:1` | 2+1 | 112.3 s | 114.6 s | −2.0% |
| TP-4 `1:1:1:1` | 2+2 | 123.5 s | 126.0 s | −2.0% |

All runs 0 mismatch. Crossing cards is within ±3%: a small cost for PP/K=2 and a
small gain for K=3/4 tensor parallelism, where each rank gets more SMs.

## Correction: per-token latency

The walls above are deployment lifecycles. Per-token (warm, turn 0): PP-3
same 60 ms / split 59 ms; PP-4 same 68 ms / split 70 ms. Crossing cards is
neutral for per-token latency (within ±3%), consistent with the corrected
RQ3 answer in `RESULTS-answers.md`.
