# Spec 273 · T40c 第一切片回执：MoE 路由 / Sinkhorn / sink softmax 独立参考

> 分支 `spec273`。实现 C15 MoE/attention 路径的独立 CPU 参考（sigmoid top-K 路由、
> Sinkhorn 归一化、attention-sink softmax），作为后续 CUDA 内核与整层组合的 oracle。
> 尚未实现内核、MoE 整层组合或 GPU 数值证据（T40c 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-moe.hpp/.cpp`（新增） | `referenceMoeRouting(logits[tokens,experts], tokens, experts, topK)`：sigmoid gate、按分数降序（tie→小 id）取 topK、选中分数归一到 1；`referenceSinkhorn(matrix[rows,cols], rows, cols, iterations)`：行/列交替归一；`referenceAttentionSinkSoftmax(scores, sinkLogit)`：sink 作为额外 softmax 类 |
| `tests/unit-tests/spec273-moe-reference.t.cpp`（新增） | 3 用例/37 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-moe-reference` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-moe-reference` | exit 0 |
| `./build/spec273-moe-reference` | **3/3 cases、37/37 assertions PASS** |

覆盖：偏好专家 0/2 的 token 路由与归一权重；全零 logits 的 tie 按 id 选择且权重 0.5/0.5；单专家=1；
topK 越界/logit 数不符/NaN logit 拒绝；Sinkhorn 全 1 得 0.5、非均匀 50 次迭代后行列和≈1、entries∈(0,1)、
非正/空/0 迭代拒绝；sink softmax 三类和=1、sink=-100 时 sink 类≈0、空行/inf sink 拒绝。

## 3. 边界（未完成）

- 无 CUDA/ORT custom-op 内核与 GPU 数值（T40c 验收）；Muon/Sinkhorn 迭代次数与官方实现对齐待真实导出；
- 未实现 group-limited routing（8 组 top-4 组）、expert bias、共享专家计数等官方细节；
- 未做 MoE 整层组合对独立参考（T40c/T42）。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 141、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 43、carried-state 59、kernel-abi 69、engram 44、quant 60、moe 37）。

## 5. 第二切片：group-limited 路由参考（2026-11-30）

**新增**：`referenceGroupLimitedMoeRouting(logits, tokens, experts, groups, groupTopK, topK, bias)`：
组分数 = 组内 selection score 最高的 `groupTopK` 个之和；仅前 `groupTopK` 组进入候选；最终 topK 按
selection score（sigmoid affinity + bias）选择；权重仍用原始 affinity 归一。

**实测**：`spec273-moe-reference` **4/4 cases、52/52 assertions PASS**——组 0 主导时只选组 0 专家；
bias 作用于另一组后组准入翻转且权重仍来自 affinity；无组限制时与普通 top-K 一致；
专家数不可分组/groupTopK 越界/topK 超出候选组容量/bias 数量不符均拒绝。

**仍缺**：官方 8 组 top-4 配置与真实 mask 对账、CUDA 路由内核、整层组合（T40c/T42）。
