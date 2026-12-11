# Spec 283 verdict: what is answered, what is partial, what is out of scope

2026-12-11. This record maps the spec's questions to evidence and states the
scope limits. All latency numbers are the requester's per-token gap
(`phase=tokenReceived`, turn 0, warm), not the deployment wall time.

## Answers

### RQ1 怎么切

- Single 32/32 request on the host: OneProvider 18–19 ms/token; PP-2 47–48;
  PP-3 59; PP-4 68; TP-2 431; TP-3 525; TP-4 606.
- PP pays only in decode: TTFT 2.6–3.6 s equals OneProvider, and each extra
  stage adds ~30–40 ms/token.
- TP pays in prefill and decode: TTFT 15–22 s, decode 431–606 ms/token.
- Cut position is irrelevant: PP-2 cuts 1/6/12/18/24/30 all 47–51 ms; PP-3
  `1:1:34` = `12:12:12`; PP-4 `1:1:1:33` ≈ `9:9:9:9`. Per-layer GPU compute
  (~1–2 ms) is far below one handoff (~30–50 ms), so K and handoff budget
  decide the cost, not layer balance.
- Unequal TP weights do not help (TP-2 `1:2` 460 / `1:3` 450 vs `1:1` 431 ms;
  TP-3 variants 502–521 vs 525 ms).

### RQ2 什么因素影响

Per token, PP-3 over MiniNDN (warm): base 67 ms, 10 Mbit 93 (+39%), 10 ms
119 (+78%), 30 ms 243 (+263%), 0.1% loss 64, 1% loss 231 (+245%). OneProvider
stays flat at 18–21 ms across all nine conditions. So per token both delay and
loss are first-order, bandwidth matters at 10 Mbit, and distribution is what
exposes the request to those costs.

### RQ3 怎么放

Same-card vs split across the two GPUs: PP-3 60 vs 59 ms, PP-4 68 vs 70 ms
(within ±3%). Crossing cards is not a latency optimization and not a penalty;
the second card's value is capacity, which is a design fact rather than a
measurement target.

## Verification and reproducibility

- Token parity: every layout and every network condition matched the independent
  unfused ORT reference (0 mismatches) unless explicitly noted (the one failed
  cold pass at 30 ms / 1% loss).
- Materializer: TP layouts via distinct rank-digest labels; PP layouts via
  `qwen_catalog_layout.derive_catalog` plus per-stage state filtering.
- Installed execution: the installed entry runs outside the checkout with
  `env -i`.

## Partial or out of scope

| item | status |
| --- | --- |
| PP-2 cut sweep | 7 of 35 cuts measured; the shape study shows the remaining cuts add no information (all 47–51 ms) |
| PP-3/4 cut seeds | 4 extreme seeds measured; base seeds measured |
| Network interaction cells | 9-cell grid measured once each per token; single-factor cells have three blocks |
| Four-way concurrency / throughput | **not measured**: the native requester accepts exactly two independent turns and no model-request client exists outside it |
| `512/512` / `4096/512` workloads | not expressible under the streaming expansion bound (~90 tokens at K=1, ~32 at K≥3) |
| OneProvider control per network block | measured once per condition (all 18–21 ms), not repeated per block |

These gaps are documented boundaries of this host's native contracts, not
missing analysis of collected data.
