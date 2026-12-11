# T03 baseline screen: materializable layouts on one 22 GB card

2026-12-10. Host-mode baseline screen, 32/32 workload, one 22 GB RTX 2080 Ti,
source cache, no Repo. Three paired blocks per layout in a fixed order.

## Results (wall seconds, includes `cluster up`/`down` overhead)

| layout | block 1 | block 2 | block 3 | warm median |
| --- | ---: | ---: | ---: | ---: |
| OneProvider | 194.5 (cold) | 76.1 | 79.0 | **77.5** |
| TP-3 `1:1:1` | 115.3 | 113.3 | 115.9 | **114.6** |
| TP-4 `1:1:1:1` | 121.6 | 127.1 | 124.9 | **126.0** |
| PP-3 `12:12:12` | 81.7 | 85.6 | 84.4 | **85.0** |
| PP-4 `9:9:9:9` | 82.8 | 82.5 | 85.4 | **84.0** |

Every cell completed with exit 0 and **0 token mismatches** against the
independent unfused ORT reference.

## Reading

- OneProvider is the fastest for a single 32/32 request: no cross-process
  fan-out, warm median 77.5 s.
- PP-3/PP-4 cost about +9% (85.0 / 84.0 s): stages are serial for one request,
  but no per-token collectives are paid.
- TP-3/TP-4 cost +48% / +63% (114.6 / 126.0 s): the per-token partial-sum
  exchange dominates a single decode stream. This is the effect the spec's
  "TP is not a linear speedup" prediction expects, now measured locally.
- Host mode has no configured link delay, so these numbers are a layout
  ordering baseline, not a network-qualified result.

## Scope note

Only the five layouts that already have verified fixtures were screened. The
frozen 71-layout plan (`planDigest=sha256:76c563bf…`) additionally contains
TP-2/TP-3/TP-4 weight variants and 35 PP-2 cuts plus PP-3/PP-4 cut searches;
materializing them needs the per-cut planning-graph digest and per-rank
artifact digests, which the current preparation path does not emit. SC-02's
full-matrix conclusions therefore remain unsupported until that materializer
exists; this screen is recorded as partial coverage, not as the full matrix.

## Correction: per-token latency (the wall numbers above are lifecycle)

The wall times in this record are `cluster up` deployment lifecycles (boot,
assembly, request), 77–126 s, not inference. The requester's own per-token
latency is: OneProvider 19 ms, PP-3 59 ms, PP-4 68 ms, TP-3 525 ms, TP-4 606 ms
(turn 0, warm). OneProvider matches a direct ONNX Runtime run (~19 ms/token),
so the earlier ranking must not be read as an inference-speed comparison. See
`RESULTS-answers.md`.
