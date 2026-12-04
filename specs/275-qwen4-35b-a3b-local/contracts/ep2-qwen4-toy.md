# Qwen4 toy EP2 expert-parallel contract (draft)

Qwen4-35B-A3B is a 256-expert MoE; the correct multi-rank decomposition is expert
parallelism (EP), not tensor parallelism over expert intermediate channels. This
contract replaces the earlier TP2 draft. It is not implemented yet.

## Rank split

| Component | Rank 0 | Rank 1 | Cross-rank |
| --- | --- | --- | --- |
| Router / top-8 | replicated, same routing | replicated, same routing | none |
| Routed experts | experts `[0,128)` | experts `[128,256)` | per-token partial of `[T,hidden]`, then SUM |
| Shared expert | replicated computation | replicated computation | only rank0 adds it once at SUM |
| PLE / HC / attention | replicated | replicated | none |
| LM head / sampling | rank0 only | none | token feedback to both ranks |

## Rank contract

- Both ranks receive the same hidden state, position/ids and routing result.
- A rank computes only its owned experts; top-k experts outside the range contribute
  zero.
- Each layer produces one `TENSOR_PARTIAL[T,hidden]` per rank; rank0 publishes
  partial first, then both ranks consume the SUM before the next layer.
- SUM checks edge identity, epoch, rank, shape/dtype and lineage; duplicate or missing
  rank is a hard failure.
- Shared expert is added exactly once, not per rank.
- No tensor-axis split of PLE/HC/attention is required; those modules are replicated.

## Status

The old `tensor_parallel` ONNX layout is the wrong mechanism for this model and is
not required. `MoeExpertPartial` exists; EP2 role planning, SUM rank/lineage checks
and MiniNDN evidence are still missing. This document is not EP2 completion.
