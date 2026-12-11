# T04 confirmation: long request, capability limits, Pareto

2026-12-10. Host mode, one 22 GB card, source cache. These are the T04 items
that the current native contracts allow.

## Long request

| workload | layout | result | tokens vs reference |
| --- | --- | --- | --- |
| 512-token prompt, 64 generated | OneProvider | `COMPLETE`, exit 0, 208.5 s wall (cold) | 64/64, 0 mismatch |

512 input tokens are accepted; 64 generated tokens is the **largest streaming
length that fits the expansion bound for one rank**, not a resource limit.

## Two contract limits found

1. **Streaming expansion bound.** `NativeGroupProjectionBuilder` requires
   `ranks x maxGeneratedTokens <= (1 MiB / 128) / (maxGeneratedTokens + 1)`.
   For one rank that tops out near 90 tokens; for K=3/4 the feasible length is
   about 32. The spec's `512/512` and `4096/512` workloads are therefore not
   expressible with `TOKEN_STREAMING`; they would need a stretched bound or a
   batched `streamingOperationStride` (a code change with wire-size impact).
2. **Local profiles force streaming.** `prepare-native-deployment.py` rejects
   any `outputMode` other than `TOKEN_STREAMING`, so the FULL/non-streaming
   escape hatch is not available through the maintained local profile path.

## Concurrency capability gap

`DI_NativeRequester` accepts `independent_requests` with **exactly two turns**
(`examples/DI_NativeRequester.cpp:580` and `:1339`). A four-way concurrent batch
therefore has no maintained entry point; the serial two-turn runs must not be
reported as concurrency. Implementing it needs a native requester change
(bounded N-turn submission plus per-request handles), which remains open.

## Pareto and selection (measured, single 32/32 request)

| layout | warm median wall | correctness | relative to OneProvider |
| --- | ---: | --- | ---: |
| OneProvider | 77.5 s | 0 mismatch | baseline |
| PP-4 `9:9:9:9` | 84.0 s | 0 mismatch | +8.4% |
| PP-3 `12:12:12` | 85.0 s | 0 mismatch | +9.7% |
| TP-3 `1:1:1` | 114.6 s | 0 mismatch | +47.9% |
| TP-4 `1:1:1:1` | 126.0 s | 0 mismatch | +62.6% |

Selection rule supported by this data: on a single 22 GB card with one
short request, a single Provider or pipeline parallelism is preferred; tensor
parallelism pays a per-token collective that dominates a single decode stream.
TP would need a fit constraint (model larger than one device) or a throughput
regime with multiple concurrent requests to justify itself, and neither was
measured here.

## Provider restart

The screen's blocks 2 and 3 are fresh boots on the same work root after
`cluster down`; every one completed with 0 mismatches, which is the requested
restart evidence (same sealed cache reused, no re-preparation).
