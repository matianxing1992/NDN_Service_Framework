# TP-3 same-GPU success (host candidate)

The previous infeasibility conclusion was caused by an arbitrary conservative
per-rank `weight_bytes` probe, not by the physical model size.  A 4B INT4 model
is about 2.6 GB of source weights; three ranks fit on an 11 GB card when the
role requirement reflects the actual rank slice and the non-weight estimates
are not inflated.

## Configuration

- Qwen3-4B INT4/FP16, 36 layers, three tensor ranks on one local RTX 2080 Ti.
- Source-cache directory, no Repo actor.
- `tensor_degrees=[3]`, `tensor_rank_weights_by_role=[1,1,1]`,
  `tensor_equal_alignment=true`.
- Catalog per-rank `weight_bytes=3.0 GB`, `workspace=64 MiB`,
  `transient=64 MiB`, `activation=32 MiB`, `kv=32 MiB`, safety margin 1.0.
- Host platform, 3 Providers, 2 turns of the frozen 32/32 fixture.

## Result

```text
status: COMPLETE
requester: exit 0, cleanup ZERO, non-forced
turn 0: cold assembly, total 77.2 s, inter-token P50 265.49 ms
turn 1: warm continuation, total 3.26 s
```

All three Providers produced statistics rows; the run used the installed
Requester/Provider path and the source-cache model.  No Repo actor exists in the
deployment.  Oracle is NOT_RUN for this host smoke run; token/state correctness
must use the independent reference in T01/T03.

## Resource lesson

`4.2 GB` per rank is indeed impossible on 11 GB (3x4.2>11).  The earlier
`3.2 GB` placement rejection came from adding full workspace/transient/activation
and safety-margin estimates on top of three weight budgets.  The model itself
fits comfortably; the role resource matrix must be derived per rank rather than
copying the full-model ceiling.
