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
整模型、两段 PP、两 rank TP 和最小可行 Hybrid 分配。Hybrid 的功能验收沿用已完成的
短请求回执。每次调用由 DI 从受信的 Provider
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
  有界取消机制。在 Provider 分配核数内调度固定线程和有界工作队列。正式性能测试
  只执行生产推理、交付输出及维持该请求所需的状态与生命周期操作。调试日志、统计、
  profiler、KV 采集或导出及额外 checkpoint 导出用独立运行。独立参考在计时结束后运行。
- **FR-005**：用独立模型参考和受保护的真实跨 Provider 通路验证正确性。另用既有
  非 Qwen/非 INT4 的真实 ORT 测试覆盖相同被修改的执行边，以验证修改的适用范围。
- **FR-006**：在主要优化通过后，运行[本机双 Provider TP 复测矩阵](plan.md#post-optimization-tp-reruns)。
  比较 1:1 和 3:1 分片比例、逐项网络扰动下的延迟、依赖开销及输出。

## Success Criteria

- **SC-001**：原样复用同一服务策略和 Controller 版本进行受控切换，四种布局均能执行，
  各自核对实际分配及输出。无服务权限、无相应能力或无效分配在应有边界拒绝，未进计算。
- **SC-002**：同一基线能定位决定暖态 TP 墙钟的关键路径，给出相应计数、等待及未归因时间。
  会话建立、Repo 材料获取和失败样本单列，采样开销经配对检查。
- **SC-003**：同机同配置用配对样本验证通用修复。暖态四轮 TP 墙钟的配对中位改善至少
  10%，且至少 6/7 对改善。四轮逐轮通过独立 token 参考、checkpoint 认证、连续状态
  与清理检查。另在同一双 Provider 候选上用可完整采集的两轮短跑，按原容差比较每个
  epoch 的完整 KV 数值。适用的失败边界通过原断言。
  单 Provider 和 PP 控制的同口径中位时延退化各不超过 10%。三种布局固定每端 3 vCPU，
  双端使用互斥 CPU 掩码。单 Provider 合计 3 vCPU，PP 和 TP 各合计 6 vCPU。按
  [测量计划](plan.md#measurement-protocol)核对实际亲和性、ORT 线程设置和负载。
  R0 的优化目标为在该固定负载下将四轮暖态墙钟的候选中位数压至
  30 秒以内（4.27 token/s 以上）。未达到时记录实测差距和已经定位的瓶颈。
  CPU TP 候选从启动到计时解码的每个 Provider 线程峰值不得超过分配的逻辑 CPU 数。
- **SC-004**：在本机以非 Qwen/非 INT4 的小型 C++ ORT 回归覆盖已改动的通用路径。
- **SC-005**：本机矩阵逐行给出优化前后的实际布局、链路条件和请求结果。通过独立参考的
  完成样本比较延迟与依赖成本。超时按统一预算记录发生率、首个失败边界及清理结果。

## Scope

正式验收在本机完成。可用逻辑 CPU 为 `0–5`，真实推理使用 Qwen3-0.6B INT4、CPU
和 MiniNDN，每个 Provider 独占 3 个逻辑 CPU，最多两个 Provider。独立的本地 C++
用例验证通用多 rank 布局、计划投影和非 Qwen 执行行为。实现见
[调用链与类级设计](contracts/code-design.md)，验收见[测量计划](plan.md#measurement-protocol)。

验收范围移除四 Provider TP、三 Provider Hybrid 性能对照、CUDA、TigerCluster 及其他
大模型实跑。四轮计时验证 token 和连续状态，逐 epoch 完整 KV 数值检查使用两轮短跑。
四轮全量 KV 转储及完整词表 logits 采集移出验收。

## 交付状态（2026-12-03）

逐条对照需求，区分**已达成**与**未达成**。未达成项均记录了具体缺口，不用其他配置代填。
证据集中在 [t002 归因记录](evidence/t002-warm-tp-attribution.md)，任务级状态见 [tasks.md](tasks.md)。

| 需求 | 状态 | 依据 |
| --- | --- | --- |
| **FR-001** 按身份与服务授权，不再编码布局 | **达成** | 单 Provider、PP、TP、Hybrid 用字节相同的策略和同一 Controller 安装版、证书及持久身份执行，独立 oracle 通过。移除服务权限时 Provider 可用性门拒绝，未启动 Requester。 |
| **FR-002** 只执行签名且受选绑定的分配 | **达成** | 四种布局的实际 Provider 分配与固定计划一致。两个已签名 offer 无法覆盖 rank 时，请求在 `ACK_CLOSED` 被拒绝，未进入计算。聚焦测试覆盖签名、能力、绑定、撤销与 attempt。 |
| **FR-003** 拆出请求控制、预填充、解码、收尾并归因 | **达成** | [同配置校准](evidence/t002-warm-tp-attribution.md#t002-同配置计时校准与双-rank-关键路径)按两 rank 实际发布与接纳边界记录等待、计算重叠和未归因墙钟。同一 Linux boot 的配对中，开 trace 的暖轮中位高 2.44%，正式性能比较关闭 trace。 |
| **FR-004** 按复测的主瓶颈修复共享 TP 路径 | **部分** | 已修复会话缓存容量与分段等待、减少子图入口复制，并将 Core 协作处理与 role 执行合入 handler。R0 三核布局启动到退出的线程峰值各 3。30 秒和正式配对待完成。[共享 role 实测](evidence/t002-warm-tp-attribution.md#现有-handler-执行-role-就绪任务) |
| **FR-005** 独立模型参考 + 真实跨 Provider 通路验证正确性 | **部分** | 完整 K 的 1:1 候选通过真实 MiniNDN 两轮验收，独立参考的 29,818,880 个 KV 值最大绝对误差为 0.0，token、checkpoint 和清理通过。同一候选的四轮计时与最终回归还需核对。[签名计划和两轮回执](evidence/t002-warm-tp-attribution.md#完整-k-投影的签名计划和冷启动) |
| **FR-006** 优化后复测本机双 Provider TP | **部分** | R0、R1、R5 有单侧完成回执，R4 和 R6 有超时回执。固定条件的正式配对仍待完成。 |

### 未达成项与缺口

| 项 | 缺口性质 | 具体位置 |
| --- | --- | --- |
| SC-003 正确性与性能验收 | 两轮严格 KV 通过，待完成本机七对和单 Provider/PP 控制 | 完整 K 的计时候选沿用通过独立参考的原生制品。30 秒目标的差距由正式配对量化。[签名计划和两轮回执](evidence/t002-warm-tp-attribution.md#完整-k-投影的签名计划和冷启动) |
| R1（3:1 非等分） | 性能配对 | 已实跑两 rank 全模型布局，校验全部 28 层的实际权重切片、128 个 token 和 checkpoint。仍需按固定配置对比前后性能。[R1 回执](evidence/t002-warm-tp-attribution.md#r1-的-31-部署生成和模型准备) |

### 未验证事项

- 七对正式样本待完成。目前只有基线、索引和 P-256 的单次诊断与布局对照。
- R5/R6 的运行期 `tc` 配置未采集；链路条件只有 topology 声明与配置摘要为证。
- 会话缓存下限 64 只覆盖当前最深的 58 子图计划，常驻内存峰值未测量。
