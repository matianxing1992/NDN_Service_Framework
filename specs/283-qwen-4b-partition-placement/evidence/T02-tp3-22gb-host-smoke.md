# T02 TP-3 host smoke on the 2×22 GB host

2026-12-10. Functional smoke only; `oracle=NOT_RUN`. This is not qualification
and does not replace the T01 reference comparison.

## Identity

- Branch `spec283` @ `40836458`.
- Prefix `/opt/onnxruntime/ndnsf-283` (ORT 1.26.0 CUDA EP, ONNX 1.17.0).
- Sealed asset: `qwen3-4b-int4-fp16-v1` (14 files, 5.67 GB).
- Source cache: `/var/lib/ndnsf-caches/qwen4b-native`,
  `entryId=sha256:e177201b163b5b19f9985fb156f0c663302373688bf46429eb2b17c1cc112d2b`.
- Deployment `spec283-tp3-local-c90d7c2f`, platform `host`, 2 turns (32/32
  fixture), `model_input.mode=source-cache`, no repo actor.
- Providers: `provider-0/1/2` all on GPU0 (`gpu_devices=["0"]`,
  `allow_sharing=true`), roles `/LLM/Pipeline/Stage/0/Tensor/Rank/{0,1,2}`.

## Result

| field | value |
|---|---|
| operation | `COMPLETE` |
| requester | exit 0, wall 266.9 s |
| GPU0 peak | 6672 MiB (GPU1 idle) |
| turn-0 | `finishReason=max_tokens`, 32 tokens |
| turn-1 | `finishReason=eos` |
| oracle | `NOT_RUN` (host smoke) |

Both turns were served by three rank processes; the run exercised real CUDA
execution (GPU0 resident bytes rose during execution) and then idled on GPU1.
The earlier 11 GB host could not place three ranks 4.2 GB deep; this host
places them at the measured 3.0 GB/rank admission budget.

## Not covered yet

- Independent token/state reference (T01) — token equality is unproven.
- `platform.kind=minindn` topology, qdisc calibration, two-hop leaf traffic.
- PP-3 / PP-4 on 22 GB, TP-4 tuning, 64/64 fixture.
- Cold/warm source-cache reuse, Provider restart, lease/cleanup receipts.
