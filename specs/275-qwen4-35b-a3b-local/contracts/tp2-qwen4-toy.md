# Qwen4 toy TP2 rank contract (draft)

This is a design contract for extending `deriveNativeOnnxTwoRankLayouts` to the
Qwen4 custom ops. It is not implemented yet and is not evidence of TP2.

## Rank split

| Operator | Rank 0 | Rank 1 | Cross-rank |
| --- | --- | --- | --- |
| HcMix | replicated (same `mixed`/`injection`) | replicated | none |
| HcExpand | replicated | replicated | none |
| GatedDelta | value heads `[0, value_heads/2)` | value heads `[value_heads/2, value_heads)` | conv/recurrent state per rank; out projection needs SUM |
| Attention | query heads `[0, heads/2)` | query heads `[heads/2, heads)` | K/V cache replicated or all-gathered; output projection needs SUM |
| QsaProject/QsaSelect | query heads `[0, n/2)` | query heads `[n/2, n)` | selected token indices must match; exchange selected mask |
| MoeForward | routed experts `[0, experts/2)` + shared once | routed experts `[experts/2, experts)` | partial outputs SUM once |
| HcExpand after MoE | replicated | replicated | none |

## Required rank contract

- Each rank must declare the split axis and shard sizes in `value_info`.
- Dense shared inputs (`hidden`, `norm`, `block`) are replicated; their
  `weight_bytes` count twice in the TP memory accounting.
- Summed outputs must be marked as `TENSOR_PARTIAL`/`SUM` in the role plan; no
  rank may reuse a partial as a replicated tensor.
- The selected-token mask from QSA must be identical on both ranks; mismatch is
  a hard failure.
- TP2 is not qualified until both ranks execute a two-round session with matching
  reference logits and no duplicate shared-expert contribution.

## Not implemented

- `deriveNativeOnnxTwoRankLayouts` currently rejects custom domains.
- No TP2 catalog/role plan or rank tests exist yet.
- This draft must not be cited as TP2 completion.
