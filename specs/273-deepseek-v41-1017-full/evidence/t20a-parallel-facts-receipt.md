# Spec 273 · T20a 第一切片回执：parallel facts v2

> 分支 `spec273`。实现 `deepseek-v41-facts` v2 的并行事实段与度数/块对齐校验；
> v1 facts 保持逐字节兼容、仍只允许 degree=1。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `deepseek-v41-facts.hpp` | 新增 `DeepSeekV41ShardAxisKind`、`DeepSeekV41ShardableAxis`、`DeepSeekV41ExpertParallelFacts`、`DeepSeekV41ParallelFacts`；`SCHEMA_V2="ndnsf-di-deepseek-v41-facts-v2"`；`DeepSeekV41Facts::parallel`（optional）与 `validateParallel()` |
| `deepseek-v41-facts.cpp` | v2 解析（`parallel{shardableAxes[],expertParallel{count,topK,shardMultiple},blockMultiple,legalDegrees[],engramMode}`）；根键集合允许可选 `parallel`（v1 不得携带、v2 必须携带）；canonical JSON/digest 仅在 v2 包含 parallel（v1 逐字节不变）；校验：轴名唯一/非空、extent>0、block 对齐、边沿 `extent/degree` 仍对齐 block、专家轴按 `shardMultiple` 整除、degree ∈ {1,2,4,8} 且严格递增、`engramMode ∈ {host-gather,tp-row-shard,none}`、replicable 轴不参与整除 |
| `tests/unit-tests/spec273-parallel-facts.t.cpp`（新增） | 5 用例/40 断言 |
| `tests/wscript` | 新 target `spec273-parallel-facts` |
| `tests/check-profiles.json` | `sourceComponents` 登记新测试源 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-parallel-facts` | exit 0 |
| `./build/spec273-parallel-facts` | **5/5 cases、40/40 assertions PASS** |

覆盖：v1 无 parallel 且 digest 稳定/可 round-trip；v2 解析、parallel 影响身份（digest ≠ v1）；
v1 携带 parallel / v2 缺 parallel 拒绝；degree 不整除轴（60 query heads）、degree 4 切片低于 block（64/4=16 <32）、
非法 degree 3、专家切片不满足 shardMultiple、未知 parallel 字段、未知 engramMode、shardMultiple=0 均拒绝；
replicable 轴（LoRA 128）不参与整除仍合法。

## 3. 回归（实跑）

| 检查 | 结果 |
| --- | --- |
| `spec272-deepseek-catalog` | 211/211 |
| `spec272-deepseek-execution`（重建后） | **1769/1769** |
| `spec272-deepseek-stored-model` | 3629/3629 |
| `spec272-whole-region-stateful` | 2447/2447 |
| `spec273-multi-publication` | 112/112 |
| `model-contracts Spec220OnnxReference` | 687/687 |

**陈旧二进制教训**：`spec272-deepseek-execution` 为 18:02 构建、运行时报
`facts v1 must not carry a parallel section`；重建该 target 后 1769/1769 通过——属增量构建未重链的旧二进制，
不是 v2 逻辑错误（facts 库时间戳与测试二进制不一致）。后续改动 facts/catalog 相关库时需重链对应测试目标。

## 4. T20a 剩余

- 资源预算 schema 扩展（host module/集合通信缓冲，`NativeRequestCatalog.cpp:46-90` 的 7 键预算）与
  “多 stage 预算不平均掉热点”的资源公式；catalog 侧 degree>1 的接线在 T20b。
