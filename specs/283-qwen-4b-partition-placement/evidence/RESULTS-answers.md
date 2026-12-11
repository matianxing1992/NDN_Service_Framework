# Spec 283: answers to the research questions (per-token measurements)

2026-12-11. **Measurement correction.** Earlier versions of this record used the
`cluster up` wall time (boot + model assembly + request), which is 77–126 s and
is dominated by deployment lifecycle, not inference. The numbers below are the
requester's own per-token latency from `NDFNS_PHASE_TIMING ... phase=tokenReceived`
(median gap, turn 0), which is the quantity that matches a direct ONNX Runtime
run. Deployment wall time is reported separately as a lifecycle metric.

## Baseline check

| path | per-token | 32 tokens |
| --- | ---: | ---: |
| OneProvider (this pipeline) | **18–19 ms** | ~0.6 s |
| direct ORT on a single 2080 Ti (user measurement) | ~19 ms | 0.6 s |

The OneProvider path matches a direct ORT run: the distributed pipeline does not
add overhead when there is no distribution.

## RQ1 怎么切（single 32/32 request, warm, per token）

| layout | placement | per-token | vs OneProvider | 24-token generation |
| --- | --- | ---: | ---: | ---: |
| OneProvider | GPU0 | 19 ms | baseline | ~0.5 s |
| PP-2 `18:18` | 0+1 | 47 ms | 2.5× | ~1.1 s |
| PP-3 `12:12:12` | 2+1 | 59 ms | 3.1× | ~1.4 s |
| PP-4 `9:9:9:9` | 2+2 | 68 ms | 3.6× | ~1.6 s |
| TP-2 `1:1` | 0+1 | 431 ms | 23× | ~10 s |
| TP-3 `1:1:1` | 2+1 | 525 ms | 28× | ~12 s |
| TP-4 `1:1:1:1` | 2+2 | 606 ms | 32× | ~14 s |

- **PP cost is a per-stage handoff**: roughly +30–50 ms per extra stage, so it
  grows linearly with K.
- **TP cost is a per-token collective over NDN**: +400–600 ms per token,
  20–30× the single-provider latency.
- **Cut position does not matter**: PP-2 cuts at 1, 6, 12, 18, 24, 30 all
  measured 47–51 ms per token; PP-3 `1:1:34` 59 ms (= `12:12:12`), `1:17:18`
  54 ms; PP-4 `1:1:1:33` 68 ms and `1:11:12:12` 69 ms (= `9:9:9:9`). Even a
  1-layer stage costs the same as a balanced one, because per-layer GPU compute
  (~1–2 ms) is far below one handoff (~30–50 ms). Choose K by capacity and
  handoff budget, not by layer balance.
- **Unequal TP weights do not help**: TP-2 `1:2` 460 ms / `1:3` 450 ms vs `1:1`
  431 ms; TP-3 `1:2:1` 502, `1:3:1` 504, `1:1:2` 521, `3:3:2` 514 vs `1:1:1` 525.
  Re-balancing shards does not remove the per-token collective.

### TTFT 与 decode 的拆分（同一批 warm 运行）

| layout | TTFT（32 token prefill） | decode（24 token） | 每 token |
| --- | ---: | ---: | ---: |
| OneProvider | 2.67 s | 0.74 s | 18 ms |
| PP-2 | 2.63 s | 1.62 s | 48 ms |
| PP-3 | 3.06 s | 2.00 s | 59 ms |
| PP-4 | 3.55 s | 2.39 s | 68 ms |
| TP-2 | 15.0 s | 15.3 s | 431 ms |
| TP-3 | 17.7 s | 20.3 s | 525 ms |
| TP-4 | 21.7 s | 25.3 s | 606 ms |

PP 的 TTFT 与 OneProvider 基本相同（2.6–3.6 s），代价全在 decode 的逐 token 交接；
TP 连 prefill 也被拖慢到 15–22 s，因为每个 rank 的切片都要参与逐层集体通信。
所以「短请求」与「长生成」在这三种切法下的相对代价不同：PP 只在 decode 付钱，
TP 在 prefill 和 decode 都付。

## RQ2 什么因素影响（PP-3 over MiniNDN, warm, per token）

| condition | per-token | vs base | correctness |
| --- | ---: | ---: | --- |
| base 1 ms / 1000 Mbit / 0% | 67 ms | baseline | 0 mismatch |
| bw10 1 ms / 10 Mbit | 93 ms | +39% | 0 mismatch |
| d10 10 ms | 119 ms | +78% | 0 mismatch |
| d30 30 ms | 243 ms | +263% | 0 mismatch |
| l01 0.1% loss | 64 ms | −4% | 0 mismatch |
| l1 1% loss | 231 ms | +245% | 0 mismatch |

- **OneProvider is flat at 18–21 ms across all nine conditions**: a single hop
  removes every network sensitivity.
- **Delay matters a lot per token** (+78% at 10 ms, +263% at 30 ms), because
  each token crosses the path twice; the earlier "delay is small" reading was an
  artifact of the boot-wall metric.
- **Loss costs as much as 30 ms delay** (+245% at 1% loss), again per token.
- **Bandwidth does matter at 10 Mbit** (+39%), because per-token payloads and
  manifests are pulled every step.
- MiniNDN adds ~270 ms/token to the host TP-3 figure (804 vs 525 ms) — the
  network term dominates the compute term for distributed layouts.

## RQ3 怎么放（same card vs across the two GPUs）

| layout | same-card | split | delta |
| --- | ---: | ---: | ---: |
| PP-3 | 60 ms | 59 ms | −1.7% |
| PP-4 | 68 ms | 70 ms | +2.9% |

Placement is neutral for per-token latency (within ±3%). The value of the second
card is **capacity** (running a model that does not fit one device), which is a
design fact, not a measurement target; the experiment only establishes that
crossing cards is not a latency optimization and not a penalty.

## Other confirmed boundaries

- Long request: the streaming expansion bound caps `maxGeneratedTokens` at ~90
  for K=1 and ~32 for K≥3, so `512/512` is not expressible. The feasible long
  run (512 input / 64 output) held 19 ms/token on OneProvider.
- Concurrency: `independent_requests` accepts exactly two turns; four-way
  concurrency has no maintained entry point, so throughput and tail latency are
  **unmeasured**.
- Deployment lifecycle (boot + assembly + request wall) is 77–126 s and is
  reported in `T02`/`T03` records; it is not an inference measurement.
