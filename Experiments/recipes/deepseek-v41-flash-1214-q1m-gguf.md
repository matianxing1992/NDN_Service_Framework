# DeepSeek V4.1 Flash 1214 Q1_M GGUF (text-only) source recipe

Frozen source for the Q1_M CPU PP-2 local prepared-cache path. The source is
text-only: five `UD-IQ1_M` shards (the fifth is the Engram IQ4_NL table) plus
the official tokenizer/config. Vision `mmproj` and DSpark files are intentionally
excluded.

| field | value |
| --- | --- |
| Hugging Face model | `unsloth/DeepSeek-V4.1-Flash-1214-GGUF` |
| frozen revision | `d84dcdef7b153330554f89c54070152486b12b8f` |
| official tokenizer/config | `deepseek-ai/DeepSeek-V4.1-Flash-1214` revision `1589ebaad349c28fa53ee02584ff0b48c1728522` |
| files | 5 GGUF shards + `tokenizer.json` + `tokenizer_config.json` + `config.json` |
| GGUF payload | 250,404,355,421 B (250.4 GB) |
| local target | `<TARGET>/source` |
| extraction | `Experiments/recipes/download-deepseek-v41-flash-1214-q1m-gguf.sh <TARGET>` |

## File identities

| file | bytes | SHA-256 |
| --- | ---: | --- |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00001-of-00005.gguf` | 5,782,365 | `0043c09c0d63783321477d5fafd0193f005630fb1c57e949b491e33548cbb183` |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00002-of-00005.gguf` | 49,707,334,240 | `36bc7270971093bad1e2300ef99302121973e85c5b124c96bbc5608fa4f406eb` |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00003-of-00005.gguf` | 49,292,779,104 | `630f1151db692d98b0f40d3c24c780233f741e5de2be0379454b51c57e3e3dc4` |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00004-of-00005.gguf` | 40,803,169,120 | `0d67a5048cb6c18923149553d6690c5baf0b7fa4870aaf356b88d43ffd06e751` |
| `DeepSeek-V4.1-Flash-1214-UD-IQ1_M-00005-of-00005.gguf` (Engram IQ4_NL, to be confirmed by metadata census) | 110,595,290,592 | `64315411878314acf0910127e2c8693ad854d37517953218bf9570ac8bff5371` |
| `tokenizer.json` | 6,367,257 | `c90dfa01249db1be4245780a052ede752e1361c612ac6d08e2bdada7d599476b` |
| `tokenizer_config.json` | 801 | `6ac8c8dc065ed118161d02dd532749ae3f52c243deac27872134fae2f50d8547` |
| `config.json` | 3,311 | `8be45ce0476004a3f529fd896115a4a2e800a129ad2d3ec05b16050f52e21879` |

The downloader resumes `.part` files, checks byte size and SHA-256 before
renaming each shard into `source/`, and writes `source-manifest.json` plus
`READY`. Missing, truncated, wrong-hash, or mismatched revision inputs fail
without `READY`.

## Local prepared cache

The source and prepared cache may coexist during preparation. The prepared
cache is built with the native indexer and then reopened from a fresh process:

```bash
ndnsf-di-gguf-index --pipeline-material <requester.json>
ndnsf-di-gguf-index --stage-pipeline-material <requester.json> Stage0 <source> <stage0>
ndnsf-di-gguf-index --stage-pipeline-material <requester.json> Stage1 <source> <stage1>
ndnsf-di-gguf-index --pipeline-material <requester.json> Stage0 <stage0>
ndnsf-di-gguf-index --pipeline-material <requester.json> Stage1 <stage1>
```

After both stage directories are verified from a fresh process, delete only
`<TARGET>/source`; keep the sealed indexes, metadata shard, stage directories,
and tokenizer/config. The source manifest and preparation receipt are retained
as identity history.

## Requirements and limits

- 5 GGUF shards total 250,404,355,421 B; Q1_M Engram table is expected to be
  IQ4_NL (110.6 GB), but the actual tensor types must be checked by T02 census.
- Q1_M source + prepared cache is about 500.8 GB; ensure the destination has
  at least 2 GiB reserve beyond that.
- Local CPU path uses the native `deepseek-v41-gguf-cpu` stage runner. The
  expert matrix mapping supports `IQ1_M`; non-expert tensor types and Engram
  projection types must pass T02 before claiming support.
- The Q1_S quant preset is not a supported fallback for this path. UD-IQ1_M tensors do include `IQ1_S`/`IQ2_S` block types, and the native CPU expert path maps them (see `evidence/q1m-tensor-census.json`). Q2/Q4 are not success or fallback paths for Spec 291.
- The workload is a functional MiniNDN CPU PP-2 check, not a production
  quality/throughput benchmark. Use the official tokenizer identity above.
