# T002 暖态 TP 关键路径归因

**候选**: `/usr/local`（2026-12-02 安装，含 T001 `72a3cbefe` + `a8ab65545`）
**配置**: `qwen06b-tp-cpu`，2 节点，6 actor，`/spec259/t002`
**work root**: `/var/lib/spec259-t002/run`
**boot**: prepare `9ffc153a40204b7b9ea859d6d6dfb6c0`，up `7aebcebd7cff443c895cf571b449edfd`

## 实测结果

| 阶段 | 结果 | 耗时 |
| --- | --- | --- |
| `cluster prepare` | `PREPARED`，6 进程全部 `ZERO` 干净退出 | Repo prepare 69.95 s |
| `cluster up` | `FAILED` / `REQUESTER_EXIT:1` | requester wall 61.15 s |

## 第一个失败边界

```
provider-0: NSDSF_DI_ONNX_SESSION_LOAD role=/LLM/Pipeline/Stage/0/Tensor/Rank/0/INIT/0
            provider=cpu resident=true cacheHit=false loads=1 hits=0 residentEntries=1
provider-0: DI_ONNX_SESSION_CACHE_CAPACITY: all resident sessions are active
```

`OnnxRuntimeSessionCache.hpp:33` 的 `maxEntries` 默认值是 **1**，而
`NDNSF-DistributedInference/cpp/ndnsf-di/Provider.cpp:1120,1193` 用**默认构造**实例化，
所以每个 Provider 的常驻会话上限是 1。

TP 角色在已有一个 resident 会话（`INIT/0`）后仍需要第二个会话，容量检查遍历
`shared->entries` 找不到 `activeLeases == 0` 的候选，于是抛出该错误
（`OnnxRuntimeSessionCache.cpp:234`）。

## 墙钟分解（requester 侧，实跑）

| 区间 | 值 | 来源 |
| --- | --- | --- |
| requester 进程墙钟 | 61.15 s | `requester.wall_seconds` |
| 首个 SELECTION 提交 | steady_us 25.65 s | `SELECTION_PUBLISHED` |
| `RESPONSE_OBSERVED` | steady_us 25.71 s | 同上 |
| `COMPLETED` | steady_us 25.71 s | 同上 |
| **inflightDuration** | **58 928.75 ms** | `COMPLETED` 事件 |
| queuedDuration | 0.073 ms | 同上 |
| provider 侧 EXECUTION_DONE | steady_us 25.71 s | `provider-0.log` |

启动与准备占 25.65 s；失败发生在 provider 侧准备阶段，`selectionLagUs=588949`
（0.59 s），随后在 `DI_FIXED_ASSIGNMENT_WORK completed=0` 处终止。

## 与历史数据的对照

历史记录（`d51f4e247:evidence/mini-ndn-0p1ms.md`）给出的暖态 TP 墙钟是
454–602 s，且每 rank 每轮约 1,850 次 manifest 就绪等待、ORT 实际执行仅 2.3–3.7 s。
**本次运行没有复现那个量级**，因为它在会话容量处就失败了，未进入重复的窗口循环。
因此这次结果回答的是"第一个阻断点是什么"，不是"99–140 s 花在哪里"。

## 结论与下一步

T002 的第一个可验证优化点已定位：**会话缓存的常驻容量对多角色 Provider 不足**。

但这是否是 Spec 记录的 99–140 s 瓶颈，本次未证。下一步要么把容量配置暴露出来并复测，
要么先确认单角色 Provider 是否需要第二个会话；后者决定这是配置缺陷还是使用缺陷。
在拿到容量足够的运行之前，56 倍的墙钟差距仍未归因。

**未声称**：没有配对样本，没有 warm turn 的 oracle 核对，没有复现历史 TP 量级。
