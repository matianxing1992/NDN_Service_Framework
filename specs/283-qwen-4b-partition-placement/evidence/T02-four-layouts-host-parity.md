# T02 four layouts on the 2×22 GB host: completion and token parity

2026-12-10. Host smoke (`platform=host`), source cache, no Repo, three or four
Providers sharing GPU0 (`allow_sharing=true`). `oracle=NOT_RUN` in the native
run; parity below is against the independent unfused ORT reference in
`T01-reference-and-token-parity.md`.

| layout | providers | status | requester wall | GPU0 peak | tokens vs reference |
| --- | ---: | --- | ---: | ---: | --- |
| TP-3 `1:1:1` (`3/3/2`) | 3 | COMPLETE | 266.9 s | 6672 MiB | 24/24 + EOS, 0 mismatch |
| PP-3 `12:12:12` | 3 | COMPLETE | 156.9 s | 5326 MiB | 24/24 + EOS, 0 mismatch |
| PP-4 `9:9:9:9` | 4 | COMPLETE | 143.7 s | 6540 MiB | 24/24 + EOS, 0 mismatch |
| TP-4 `1:1:1:1` | 4 | COMPLETE | 281.2 s | 7108 MiB | 24/24 + EOS, 0 mismatch |

Every wall time includes cold Provider assembly, so the values are not a
performance comparison; they only prove the layouts fit and execute. GPU1 was
idle in all four runs.

## TP-4 fixture correction

The handed-over `fixtures/tp4` used `weight_bytes=2.5 GB` per rank and failed at
preparation with `native role weight budget is below its consumed initializers`
(reported as `SOURCE_IDENTITY_MISMATCH` at the request stage). Every rank
carries the full FP16 token embedding (~1.24 GB) plus its INT4 slice, so the
budget was raised to `3.0 GB` — the value already proven by TP-3 — and the
profile's `catalog.sha256`/`bytes` were rebound to the edited catalog. The
rerun completed and matched the reference.

Practical ceiling for this card: 4 ranks x 3.0 GB budget = 12 GB weights plus
four ORT CUDA contexts/arenas, observed peak 7.1 GiB, well inside the 19.8 GB
admission cap. K=5/6 would need the same measured check.

## Still open for T02

- `platform.kind=minindn` topology, qdisc calibration, leaf-to-leaf traffic.
- Cold/warm source-cache run and Provider restart receipts.
- 64/64 fixture for the formal screen.

## Cold vs warm assembly (TP-3, same deployment and work root)

| run | requester wall | note |
| --- | ---: | --- |
| cold | 266.9 s | first boot, provider assembly cache empty |
| warm | 111.9 s | same deployment, cache hit; **2.4x** faster |

Warm turn-0 tokens still match the reference exactly (0 mismatch), so reuse did
not change numerics.

## 64/64 workload rejected by the streaming expansion bound

A TP-3 run with a 64-token prompt and 64 generated tokens fails at
`ACK_CLOSED`: `group operation expansion exceeds wire bounds`
(`NativeGroupProjectionBuilder.cpp`). The bound is
`(1 MiB / 128) / (maxGeneratedTokens + 1)` group operations; with 64 tokens the
limit is 126 while 3 ranks x 64 streaming operations need 192. At 32 tokens
(3 x 32 = 96, limit 327) the same layout passes. The screening workload is
therefore fixed at 32/32 in `plan.md`, and 64/64 remains a documented contract
boundary rather than a resource limit.
