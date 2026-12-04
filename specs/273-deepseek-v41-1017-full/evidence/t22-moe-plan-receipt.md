# Spec 273 · T22 第一切片回执：专家并行放置计划

> 分支 `spec273`。实现 T22 前置的 expert-parallel 放置计划：每 rank 持有连续、
> shard-multiple 对齐的专家区间，degree>1 时标记需要 partial sum；尚未做 MoE lowering/整层组合（T22 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-moe-plan.hpp/.cpp`（新增） | `DeepSeekV41MoeExpertShard{rank,expertBegin,expertEnd}`、`DeepSeekV41MoePlan{expertCount,topK,shardMultiple,shards,sharedExpertReplicated,partialSumRequired}`、`nativeDeepSeekMoePlan(facts, degree)` |
| 规则 | degree 必须 legal；专家数被 degree 整除；per-rank 专家数是 `shardMultiple` 的倍数；rank 区间连续覆盖全部专家；shared expert 每 rank 复制；degree>1 → partial sum 需要 |
| `tests/unit-tests/spec273-deepseek-moe-plan.t.cpp`（新增） | 2 用例/74 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-deepseek-moe-plan` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-deepseek-moe-plan` | exit 0 |
| `./build/spec273-deepseek-moe-plan` | **2/2 cases、74/74 assertions PASS** |

覆盖：degree 1/2/4/8 的连续专家区间（384/degree）、区间和与 `shardMultiple` 对齐、`partialSumRequired`
与 shared expert 标记；非法 degree（3）拒绝；不整除的 shard multiple 由 facts 解析先拒。

## 3. 边界（未完成）

- 未实现 MoE lowering/plan（专家权重切片、routing partial、shared expert 只计一次、跨 rank 值不串）；
- 未做 CUDA EP partial-sum 与整层参考（T22 验收）；
- 真实 1017 的专家权重/scale 字节与独立参考尚未对账。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 170、parallel-facts 45、resource 32、parallel-catalog 95、
publication-transport 16、tp-slices 788、host-module 84、carried-state 79、kernel-abi 85、engram 84、quant 233、
moe 52、oracle 49、capacity 16、partition 23、moe-plan 74）。

## 5. 第二切片：shared expert 单次归约校验（2026-11-30）

**新增**：`DeepSeekV41MoeContribution{rank, routedExperts, sharedExpert}` 与
`nativeValidateMoePartialContributions(plan, contributions)`：
- 每个 rank 恰贡献一次且必须有 routed-expert 输出；
- shared expert 在**整个 reduction 中只出现一次**，且（degree>1 时）只能由 egress rank（最后一个 rank）计数，
  防止每 rank 复制 shared expert 后重复计入 partial sum。

**实测**：`spec273-deepseek-moe-plan` **3/3 cases、81/81 assertions PASS**——正常单次计数通过；
shared expert 在非 egress/两个 rank 计数、缺 rank、重复 rank、无 routed 输出、越界 rank 均拒绝。

**仍缺**：MoE lowering/CUDA partial-sum 与真实路由参考（T22/T40c）。
