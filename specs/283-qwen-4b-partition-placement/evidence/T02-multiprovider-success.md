# Spec 283 multi-Provider host successes

All runs use the installed host candidate, Qwen3-4B INT4/FP16, source-cache
deployment with no Repo actor, two turns of the frozen 32/32 fixture, and
non-forced cleanup.  They are host smoke evidence; the independent token/state
oracle has not yet been run.

| Layout | Providers | Status | Turn 0 total / P50 | Turn 1 total | Statistics |
| --- | ---: | --- | --- | --- | --- |
| TP-3 `1:1:1` aligned `3/3/2` | 3 | COMPLETE | 77.2 s / 265.49 ms | 3.26 s | 3 Provider files |
| PP-3 `12:12:12` | 3 | COMPLETE | 27.12 s / 23.49 ms | 0.50 s | 3 Provider files |
| PP-4 `9:9:9:9` | 4 | COMPLETE | 28.73 s / 27.89 ms | 0.58 s | 4 Provider files |

## Resource correction

The earlier "TP-3 cannot fit 11 GB" conclusion was wrong because it multiplied
full-model auxiliary estimates per rank.  With measured/validated rank material
budgets (`weight_bytes=3.0 GB` for TP-3; `2.0 GB` per PP stage) and minimal
workspace/transient/activation/KV estimates, TP-3, PP-3 and PP-4 all run on one
11 GB RTX 2080 Ti.  A per-rank 4.2 GB budget remains impossible and must not be
used.

## Configuration notes

- TP-3: `tensor_degrees=[3]`, `tensor_rank_weights_by_role=[1,1,1]`,
  `tensor_equal_alignment=true`, rank artifacts 3.
- PP-3/PP-4 catalogs derived with the authoritative `apply_pipeline_layout`;
  `declared_cpu_ops` must include the Qwen metadata ops, otherwise the CUDA
  session refuses the CPU fallback at creation.
- PP-3 uses stage layer ranges `[0,12)/[12,24)/[24,36)`;
  PP-4 uses `[0,9)/[9,18)/[18,27)/[27,36)`.
- TP-3 artifact/statistics: root `spec283-tp3q`.
- PP-3/PP-4 roots: `spec283-pp3d`, `spec283-pp4b`.
