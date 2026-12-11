# T01 reference and TP-3 token parity

2026-12-10. Independent unfused ONNX Runtime reference for the frozen 32-token
fixture, compared against the native TP-3 deployment on the 2×22 GB host.

## Reference identity

- Generator: `Experiments/prepare-spec283-qwen-4b-reference.py` (python
  `onnxruntime-gpu` 1.23.2, `CUDAExecutionProvider`,
  `GraphOptimizationLevel.ORT_DISABLE_ALL`, greedy argmax, EOS {151645,151643}).
- Graph: sealed `canonical/model.onnx` (36 layers, 8 KV heads, head 128,
  MatMulNBits block 32).
- Inputs: turn-0 = the 32 frozen token ids from `fixtures/tp3/profile.json`;
  turn-1 = its 30 token ids. `maxNewTokens=24`.

| file | generated tokens | first ids | sha256 (head) |
| --- | ---: | --- | --- |
| `reference-turn-0.json` | 24 | 785, 2701, 374, 279 | `720cb40642c7ad9d` |
| `reference-turn-1.json` | 1 (EOS) | 151645 | `9bf0ad91707d901b` |

## Comparison with the native run

Native deployment `spec283-tp3-local-c90d7c2f`, boot
`6e8906f0c6ea4f3f930a828c09c89a15`, three ranks on GPU0, source cache.

| turn | reference | native | verdict |
| --- | --- | --- | --- |
| 0 | 24 tokens | 24 tokens, identical order | **0 mismatches (24/24)** |
| 1 | `[151645]` | `[151645]`, `finishReason=eos` | **identical** |

So the TP-3 sharded execution reproduces the unsplit reference exactly for this
workload; token agreement is proven for these two inputs only, not for the
whole screening matrix.

## Unit contracts run

- `tp-tests --run_test=TensorParallel/PlanAndPlacement/ThreeRankEqualAlignmentUsesLargestRemainder`:
  pass (`No errors detected`), i.e. `8 KV heads → 3/3/2` largest-remainder
  alignment with independent FFN block alignment.
- `pytest tests/python/test_spec283_qwen_4b_plan.py`: 3 passed (plan validation
  and reference rejection).

## Known gap in the wider tp-tests suite

Running the whole `tp-tests` binary aborts 49 of 199 cases with
`MODEL_ASSET_GRAPH_MISSING: <dir>/canonical-source.onnx`. That fixture (a
canonical *source* graph, distinct from the sealed runtime graph) is not part of
the sealed asset and is not produced by the current preparation path; the
affected cases are pre-existing model-asset fixtures, not spec283 regressions.
The spec283-specific case above is unaffected.
