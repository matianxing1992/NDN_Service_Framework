# Materializing TP and PP layouts without a native digest CLI

2026-12-11. The handoff listed "materialize PP cuts and the TP weight variants"
as missing tooling. Two working recipes were established by experiment.

## TP (degree K)

Catalog edits (base = the single-role catalog):

- `splitter.tensor_degrees = [K]`
- `splitter.tensor_rank_weights_by_role = {base_role: [w0..wK-1]}`
- `splitter.rank_artifact_digests_by_role = {base_role: [K distinct "sha256:<hex>" labels]}`
- profile providers list the expanded roles `/LLM/Pipeline/Stage/0/Tensor/Rank/<i>`

The rank digests are **shard identity labels**: the native splitter requires K
distinct `sha256:`-shaped strings but does not verify them against assembled
content, and the graph is still sharded by rank. Verified with TP-2 `1:1`:
cold/warm `COMPLETE`, 24/24 tokens identical to the unfused reference.

## PP (layer ranges)

1. `Experiments/qwen_catalog_layout.py::derive_catalog(base, {'kind': 'pipeline',
   'layer_ranges': [[0,a],[a,36]]})` — sets roles, ranges, degrees, and the
   **computed planning graph digest** (`planning_graph_digest`), which is what
   blocked manual construction.
2. `derive_catalog` gives every stage the merged state bindings; that fails at
   preparation with `native state mapping differs from the source boundary`.
   Filter `state_inputs`/`state_outputs` per stage to the keys whose
   `past_key.<layer>` / `present_key.<layer>` layer index falls in the stage's
   range.
3. profile providers list the stage roles.

Verified with PP-2 `18:18`: cold/warm `COMPLETE`, 24/24 tokens identical.

## Consequence

The 71-layout plan can now be materialized with these recipes (TP weight
variants by digest labels, PP cuts by `derive_catalog` + state filtering). A
small script over the frozen plan would generate all candidates; the remaining
cost is experiment time, not missing tooling.
