# TP-3 same-GPU feasibility boundary

The Spec 283 TP-3 candidate uses three ranks of one 36-layer Qwen3-4B model
sharing the same RTX 2080 Ti (11,264 MiB).  The rank artifact contains the
full FP16 embedding in every rank, even when the INT4 projection weights are
split.

Measured admission boundary on the installed host candidate:

| per-rank `weight_bytes` in catalog | observation |
| ---: | --- |
| 2.5 GB | rejected before assembly: `native role weight budget is below its consumed initializers` |
| 2.8 GB | rejected before assembly: same consumed-initializer assertion |
| 3.2 GB | role budget accepted; requester rejects placement: `fixed placement Provider is not feasible for role /LLM/Pipeline/Stage/0/Tensor/Rank/0` |
| 4.2 GB | clearly incompatible with three ranks on 11 GB and also rejected at placement |

Therefore three TP-3 providers cannot be placed on one 11 GB card with the
current per-rank material (duplicated FP16 token embedding plus rank weights).
This is an admissible outcome under SC-01/SC-04 when the environment cannot
hold the layout; it must be recorded rather than replaced by a one-Provider run.
The 22 GB rented 2080 Ti is the next eligible environment.  A second option is
provider-side sharing of the immutable embedding initializer across ranks, but
that is an execution-model change and requires separate acceptance.

## TP-4 same-GPU check

A TP-4 profile with the same full FP16 embedding in each rank and
`weight_bytes=2.6 GB` also fails before assembly with
`native role weight budget is below its consumed initializers`.  With the
observed TP-3 admission threshold above 2.8 GB per rank, four ranks cannot fit
on the same 11 GB device.  TP-4 therefore has the same physical infeasibility
as TP-3 on the local card, and must be run on the 22 GB rented device or after
an embedding-sharing change.

## Correction

The earlier TP-3/TP-4 infeasibility table used arbitrary catalog budgets and
full-model auxiliary estimates, not measured rank slices.  A TP-3 host run with
the actual rank weight requirement (3.0 GB) and non-inflated auxiliary estimates
reached `COMPLETE` on the same 11 GB card.  See
`T02-tp3-success.md`.  The 4.2 GB-per-rank arithmetic is still impossible; the
fix is correct per-rank resource accounting, not declaring the layout
physically impossible.
