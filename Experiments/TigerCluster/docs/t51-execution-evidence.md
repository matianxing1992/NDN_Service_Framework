# T51 execution evidence index (Tiger)

Frozen model: `/project/tma1/ndnsf-di/models/deepseek-v41-flash-1017-gsq-rco-65d53bc8`
(six files, 248,834,257,920 bytes). All jobs below are CPU/`-ngl 0` unless noted.

| Job | Node | Result | Evidence |
| --- | --- | --- | --- |
| 315120 | itiger08 | llama.cpp reference loaded six shards, prefill 12.3 t/s | recipe / `t51-runner-smoke-receipt` |
| 315151 | itiger01 | standalone runner emitted `{"tokens":[201]}` | `evidence/t51-runner-smoke/` |
| 315186 | itiger01 | runner serve: `count 129280`, 517124 bytes | `evidence/t51-runner-serve-smoke/` |
| 315193 | itiger01 | two serve requests: 1034248 bytes | `evidence/t51-runner-serve2-smoke/` |
| 315205 | itiger01 | NDNSF `GgufServeBackend` count 129280 | `evidence/t51-ndnsf-serve-probe/` |
| 315206 | itiger01 | same backend, two requests | `evidence/t51-ndnsf-serve2-probe/` |
| 315208 | itiger01 | `GgufLogitsRunner` TensorBundle boundary | `evidence/t51-ndnsf-runner-boundary/` |
| 315214 | itiger01 | `NativeModelRunnerSpec` factory path | `evidence/t51-ndnsf-factory-probe/` |
| 315217 | itiger10 | real expert slices 2,580,480 bytes | `evidence/t51-expert-cache/` |
| 315218 | itiger10 | real cache hit `misses 1 hits 1` | `evidence/t51-expert-cache-hit/` |
| 315219 | itiger10 | (superseded failed library copy) | log only |
| 315225 | itiger10 | three tiers equal, uploads 1 | `evidence/t51-expert-supply/` |

Verified boundaries:

- runner standard/serve transports on the real GGUF;
- NDNSF backend, runner wrapper and registered factory on real `input_ids`/`logits`;
- expert range read, cache hit, three-tier supply on real shard 2.

Not verified by these jobs:

- Provider role/profile Selection feeding the spec;
- GPU expert execution and CPU/GPU numerical equivalence;
- provider-owned lease release/cancellation on the network path;
- Qwen/Wan original-config regressions;
- T52 full 40-layer closed PP.
