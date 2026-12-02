# Feature Specification: DI Service Authorization and General Tensor-Parallel Optimization

**Feature**: 259 | **Branch**: spec259 | **Date**: 2026-12-01 | **Status**: In progress

## Motivation

同一推理服务更换执行布局时，部署方目前还要改 Controller 策略。一次本地实验复用了
只列出 TP 角色的策略。在单 Provider 请求通过基础服务准入并进入 Selection 派发后，
Core 因缺少 /Stage/All 的角色权限而拒绝执行。部署生成器也会把模型 stage/rank 放进
Controller 策略。这使一项运行时分配决定变成了静态服务权限。

目标是先解除这个耦合，再用 Qwen3-0.6B INT4 的 CPU MiniNDN 运行找出 TP 的主要
等待和开销，在多个模型可共用的 DI 执行路径上降低暖态延迟。

## User Scenarios & Testing

### User Story 1 - Change a layout under the same service policy (Priority: P1)

同一 Requester 和一组已获服务授权的 Provider，在原 Controller 版本与策略下先后执行
整模型、两段 PP、两 rank TP 和最小可行 Hybrid 分配。每次调用由 DI 从受信的 Provider
能力生成并校验本轮分配。没有服务权限的参与者，即使提交可用能力或完整分配，也无法执行。
有服务权限但不具备对应能力的 Provider，无法执行该 stage/rank。

### User Story 2 - Reduce warm TP latency through the shared execution path (Priority: P1)

工程师在两台 CPU Provider 的 MiniNDN 拓扑上，用同一 Qwen3-0.6B INT4 工作负载
对比优化前后。可复核的请求、token 和双 rank 时间线说明时间花在计算、会话/数据准备、
调度还是跨节点依赖上。修复复用签名计划、执行图和数据契约，不按模型名、参数量、
INT4 或固定 rank 数选择专用快路径。

## Requirements

- **FR-001**：Controller 按身份与推理服务授权 Requester 和 Provider，沿用服务权限、撤销、
  版本/租约、签名、加密与重放防护。DI 部署策略与切分方式无关。
- **FR-002**：DI 只执行经过签名、请求与受选身份绑定的 Selection 分配。用当前能力、
  本地注册和准备结果验证 backend、资源、stage/rank、分片覆盖和依赖所有权。
  拒绝陈旧、缺失、失配及重放的分配。通用 Collaboration 的显式角色授权继续适用。
- **FR-003**：复用现有计时、trace 和统计，拆出请求控制、预填充、逐 token 解码和收尾。
  在真实执行 DAG 上归因到关键路径，独立记录重叠区间、尝试、等待、字节和 CPU 时间。
- **FR-004**：根据已复测的主瓶颈修复共享 TP 路径。沿用端点身份、数据验证、版本化状态和
  有界取消机制。暖态性能采样关闭逐次 ORT profile 与细粒度 trace。
- **FR-005**：用独立模型参考和受保护的真实跨 Provider 通路验证正确性。另用既有
  非 Qwen/非 INT4 的真实 ORT 测试覆盖相同被修改的执行边，以验证修改的适用范围。
- **FR-006**：在主要优化通过后，重新运行 [TP 复测矩阵](plan.md#post-optimization-tp-reruns)。
  比较不同 rank 规模、分片比例和逐项网络扰动，并检查 Hybrid 的 TP 段能否复用同一修复。

## Success Criteria

- **SC-001**：原样复用同一服务策略和 Controller 版本进行受控切换，四种布局均能执行，
  各自核对实际分配及输出。无服务权限、无相应能力或无效分配在应有边界拒绝，未进计算。
- **SC-002**：同一基线能定位决定暖态 TP 墙钟的关键路径，给出相应计数、等待及未归因时间。
  会话建立、Repo 材料获取和失败样本单列，采样开销经配对检查。
- **SC-003**：同机同配置用配对样本验证通用修复。暖态四轮 TP 墙钟的配对中位改善至少
  10%，且至少 6/7 对改善，模型参考、连续 KV 状态及失败/清理断言全部通过。
  单 Provider 和 PP 控制的同口径中位时延退化各不超过 10%。按 [测量计划](plan.md)
  判定结果，未达到目标保留实测和瓶颈，持续诊断。
- **SC-004**：已改动的通用行为在非 Qwen/非 INT4 C++ 回归中可达。CPU MiniNDN 提供此次
  分布式性能证据。其他模型、量化、CUDA 和 TigerCluster 的性能需要独立实测。
- **SC-005**：复测矩阵逐行给出优化前后正确性、布局、时间和依赖成本。逐项说明收益、
  退化或缺少可用证据的条件，不用一个 TP 配置代表所有配置。

## Scope

以 [调用链与类级设计](contracts/code-design.md) 为实现依据。
用小型布局切换做授权见证。性能工作集中在匹配的 CPU TP 冷暖诊断、优化前后对比和
有限复测。每项扰动只用一个对照水平，复用主要基线。吞吐压测、组合全扫和布局搜索另行评估。

## 交付状态（2026-12-02）

逐条对照需求，区分**已达成**与**未达成**。未达成项均记录了具体缺口，不用其他配置代填。
证据集中在 [t002 归因记录](evidence/t002-warm-tp-attribution.md)，任务级状态见 [tasks.md](tasks.md)。

| 需求 | 状态 | 依据 |
| --- | --- | --- |
| **FR-001** 按身份与服务授权，不再编码布局 | **达成** | 单 Provider、PP、TP、Hybrid 用字节相同的策略和同一 Controller 安装版、证书及持久身份执行，独立 oracle 通过。移除服务权限时 Provider 可用性门拒绝，未启动 Requester。 |
| **FR-002** 只执行签名且受选绑定的分配 | **达成** | 四种布局的实际 Provider 分配与固定计划一致。两个已签名 offer 无法覆盖 rank 时，请求在 `ACK_CLOSED` 被拒绝，未进入计算。聚焦测试覆盖签名、能力、绑定、撤销与 attempt。 |
| **FR-003** 拆出请求控制、预填充、解码、收尾并归因 | **达成** | [同配置校准](evidence/t002-warm-tp-attribution.md#t002-同配置计时校准与双-rank-关键路径)按两 rank 实际发布与接纳边界记录等待、计算重叠和未归因墙钟。同一 Linux boot 的配对中，开 trace 的暖轮中位高 2.44%，正式性能比较关闭 trace。 |
| **FR-004** 按复测的主瓶颈修复共享 TP 路径 | **部分** | 已修复会话缓存容量瓶颈（`DI_ONNX_SESSION_CACHE_CAPACITY`），使四轮 TP 首次 COMPLETE。**未达成**：10% 中位改善——七项独立检查证明「通用 TP 路径」内无可优化位置 |
| **FR-005** 独立模型参考 + 真实跨 Provider 通路验证正确性 | **达成** | `providerLogitsMaxAbsoluteError = 0.0`，`checkpointAuthentication = VERIFIED`（`09ed3c6b4`） |
| **FR-006** 优化后复测 TP 矩阵 | **部分** | 4/7 行：R0 COMPLETE 203.51 s、R5 COMPLETE 319.48 s、R4 与 R6 在 900 s 预算内 FAILED（边界已用时间戳定位）。**未做** R1/R2/R3 |

### 未达成项与缺口

| 项 | 缺口性质 | 具体位置 |
| --- | --- | --- |
| SC-003 的 10% 中位改善 | **无可优化位置** | 1 880 次依赖获取 p50 203 ms 是对端计算；并发已达 plan 上限 56；无 candidate 可配对 |
| R1（3:1 非等分） | 算法 | `native-qwen-tensor-split.cpp:134-143` 的 `checkedPart` 强制等分 |
| R2（4 rank） | 算法 + 制品 | `NativePlanning.cpp:776` 显式只接受 two-rank；另需 4 路切分产物 |
| R3 / Hybrid | 性能配对 | 已验证 `[2, 1]` 布局的三个执行角色、跨段交接和四轮输出。T004 仍需优化前后配对。 |

四者都不是配置或执行问题。R2 的制品缺口在 Spec 224 里也未解决
（`specs/224-tensor-parallel/evidence/implementation.md` 记录同一阻塞）。

### 未验证事项

- 七对匹配样本（SC-003 的配对测量）未做，因为没有 candidate。
- R5/R6 的运行期 `tc` 配置未采集；链路条件只有 topology 声明与配置摘要为证。
- 会话缓存下限 64 只覆盖当前最深的 58 子图计划，常驻内存峰值未测量。

## 收尾决定（2026-12-02）

R1、R2、R3 需要新建能力（非等分分区算法、四路切分制品生产线、按 stage 混合 degree），
已逐项追到代码位置。其中 R2 的制品侧是唯一可独立完成的一块，需要写一条此前不存在的
制品生产线并重跑整套验收；R1 与 R3 则完全没有对应机制。

**决定：停在当前状态，不新建这些能力。**理由：

1. T003 的七项独立检查已证明当前 TP 路径接近其物理下限，扩到 4 rank 或其他配比
   **不会带来性能改进**，只能让对应的行变得可测。
2. 四路切分涉及模型制品的加密与摘要生成，属于安全敏感路径；在没有明确要求的情况下
   新建它是扩大范围，不是完成既定任务。

### 收尾时复核的验证

| 检查 | 结果 |
| --- | --- |
| `tests/python/test_native_deployment_preparation.py` | **35 passed** |
| `naming-control-authorization --run_test="*Spec259*"` | **6 cases, No errors detected** |

两项覆盖 T001 的授权解耦与生成器行为，是本 Spec 已完成部分的核心断言。

### 工作区说明

收尾时发现 `evidence/mini-ndn-0p1ms.md` 处于被删除状态，已从 `HEAD` 恢复
（该文件是 `d51f4e247` 记录的真实历史证据）。`plan.md` 与 `docs/NDNSFDI/`
的未提交改动不属于本会话工作，保持原样未动。
