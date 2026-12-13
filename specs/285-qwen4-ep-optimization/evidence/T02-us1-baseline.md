# Spec 285 T02 — US1 paired baseline on one candidate

Date: 2026-12-13 (America/Chicago), branch `spec285`.

## Candidate identity

| Item | Value |
| --- | --- |
| Source | `spec285` from `Experimental@e7e97749a` |
| Strata | `3f72fa2` + tracked `strata-ep-fast-overlap.patch`, built by `Experiments/qwen4-ep/build-strata-ep.sh`, binary sha256 `667f2ac802e8d4bfe38e568385622936211b78d84e099bba79ba30e445c61f92` |
| Host compiler | `g++-12` 12.5.0, nvcc 12.8.93, arch `75-real` |
| Weights | recipe `qwen4-35b-a3b-ud-iq4-xs.json`, both shards digest-verified |
| Profile inputs | `trunk.gguf` `2d1d1cd5…`, regenerated `pack/` matching the sealed profile digests, `expert-profile.bin` from the sealed profile |
| Probe | `build/exact-tensor-transport` rebuilt from current sources |
| Workload | frozen `reference-4096-512.json` (`97baef5a…`), 4096 prompt / 512 new tokens, `--expert-cache 3200 --adapt-every 2 --pcie-frac 1 --deterministic --kv fp16 --prefill 512 --spec 2 --max-context 8192` |
| EP geometry | layer 18, 64 remote slots, MTU 1500, bounded manifest, 2 rounds |

## Results (one paired boot, same candidate)

| Run | Round | TTFT s | Decode tok/s | Total s | Token match | tokens sha256 |
| --- | ---: | ---: | ---: | ---: | --- | --- |
| all-local | 1 | 7.481 | 54.78 | 16.81 | yes | `fc6fa3b4183a3b69…` |
| all-local | 2 | 6.838 | 61.15 | 15.19 | yes | `fc6fa3b4183a3b69…` |
| EP-2 | 1 | 7.471 | 47.94 | 18.13 | yes | `fc6fa3b4183a3b69…` |
| EP-2 | 2 | 6.798 | 53.28 | 16.39 | yes | `fc6fa3b4183a3b69…` |

Warm decode ratio EP-2 / all-local: round 1 **87.5 %**, round 2 **87.1 %**.
Warm TTFT ratio: 99.4 % (EP-2 is not slower). Both runs match the frozen reference bit for bit.

Historical starting point (Spec 282 T012): 48.888 vs 60.596 tok/s = 80.7 %.

## Wire and cleanup receipts (EP-2)

- 444 decode exchanges over two rounds.
- Every exchange: dispatch 3 exact Interests / 3 exact Data (~10,270 B), return 4 / 4 (~19,012 B) — the same two-serial-round-trip shape as the historical baseline.
- Captured UDP packets per direction: 3108 / 3108; NFD face deltas match.
- `setup: pass`, probe exit 0, benchmark exit 0, five owned processes exited 0 without force, no surviving namespace or interface.

## Three alternating paired boots (SC-002 basis)

Driver `Experiments/qwen4-ep/run-paired-boots.sh --pairs 3`; pair 1 runs EP-2 first, pair 2
runs all-local first, pair 3 runs EP-2 first. Every round matched the frozen reference.

| Pair | Run | Round 1 decode | Round 2 decode | Round 1 TTFT | Round 2 TTFT |
| ---: | --- | ---: | ---: | ---: | ---: |
| 1 | EP-2 | 47.95 | 53.30 | 7.502 | 6.747 |
| 1 | all-local | 53.40 | 60.99 | 7.687 | 6.765 |
| 2 | EP-2 | 47.77 | 53.20 | 7.483 | 6.763 |
| 2 | all-local | 54.29 | 61.00 | 7.523 | 6.757 |
| 3 | EP-2 | 47.94 | 53.01 | 7.581 | 6.822 |
| 3 | all-local | 54.14 | 60.67 | 7.635 | 6.829 |

Warm (round 2) medians: all-local **60.99 tok/s**, EP-2 **53.20 tok/s**, ratio **87.2 %**.
Warm TTFT medians: all-local 6.765 s, EP-2 6.763 s — EP-2 is not slower.

The measured ratio is below the SC-002 threshold of 90 %; the gap to close in T03 is
about 1.5 tok/s on this candidate. SC-005 decomposition is still open.

## Scope of this record

No optimization has been applied; this is the US1 baseline only. The EP-2 run keeps the
same two-serial-round-trip shape per direction as the historical baseline, so T03 starts
from that wire behaviour.
