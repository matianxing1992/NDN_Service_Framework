# Tasks: DI Service Authorization and General TP Optimization

**Execution mode**: STRICT_SERIAL

## Execution Progress

| ID | Status | Depends on | Evidence | Remaining | Updated |
| --- | --- | --- | --- | --- | --- |
| [T001](#t001-separate-service-permission-from-di-assignment) | PASS | — | [同一 Controller 授权的布局切换](evidence/t002-warm-tp-attribution.md#t001-同一-controller-授权的布局切换) | 单 Provider、PP、TP、Hybrid 原样复用同一 Controller 二进制、证书、持久身份和策略文件，四种固定布局均通过独立 oracle。移除服务权限在启动时拒绝，两个有效 offer 缺所需 rank 时在 ACK 关闭处拒绝。两条负路径均未执行计算。 | 2026-12-02 12:38 -06:00
| [T002](#t002-explain-warm-tp-latency-on-the-real-dependency-path) | PASS | T001 | [同配置计时校准](evidence/t002-warm-tp-attribution.md#t002-同配置计时校准与双-rank-关键路径) | 逐层连通两个 rank 的发布和接纳边界，扣除与 ORT 的重叠。暖态解码归约等待并集 9.137–9.415 s。同一 Linux boot 配对中开 trace 的暖轮中位高 2.44%，冷态材料准备和未归因时间单列。 | 2026-12-02 16:06 -06:00 |
| [T003](#t003-improve-the-shared-tp-path-and-verify-the-gain) | PARTIAL | T002 | [关闭诊断后的传输和严格 KV](evidence/t002-warm-tp-attribution.md#关闭诊断后的传输路径) | DI `3d23f0c30420dae6` 的非 Qwen、安装入口、严格 KV 和每端三线程验收通过。三个正式 TP 配对的输出均通过，候选耗时分别增加 11.62%、17.23% 和 5.35%，该候选已退役。下一版的完整性能门待验证。 | 2026-12-03 22:39 -06:00 |
| [T004](#t004-rerun-the-cpu-tp-experiments-after-optimization) | PARTIAL | T003 | [三核布局对照](evidence/t002-warm-tp-attribution.md#每-provider-三核的布局对照)、[R1 回执](evidence/t002-warm-tp-attribution.md#r1-的-31-部署生成和模型准备) | 本机只复测 R0、R1、R4、R5、R6。R1 四轮 93.184 s，784 份实际权重与缩放切片逐字节一致。R5 有 319.48 s 完成回执，R4/R6 有 900 s 超时回执。正式配对待 T003 关闭。 | 2026-12-03 16:42 -06:00 |

依次执行。实现、对应契约和验证同批落地。批次依赖及实验参数见 [plan.md](plan.md)，
源码位置、预计修改与反例见 [contracts/code-design.md](contracts/code-design.md)。
验收限于 [本机范围](spec.md#scope)。历史实验及闭环结果继续保存在现有证据记录。

## Implementation Tasks

### T001 Separate service permission from DI assignment

- [X] T001 修复并验收授权链 (FR-001/002, SC-001).
  Core/DI/部署配置作为一批处理。复用 scoped registration、Controller 基础服务权限和
  DI 已签名能力/Selection。在已有 Core dispatch fixture 添加服务级注册与旧角色注册
  的独立覆盖。用 Spec182OfferAdmission、Spec182V3Placement、原生 provider handler
  fixture 跑错误签名、不受支持的 rank、缺失覆盖、错误 owner/attempt。校验两套 DI
  policy 生成器，以及现有非 DI 角色策略和在途撤销。用统一 policy 的短 MiniNDN 切换
  跑通既有布局和负例，冻结通过的安装候选，作为 T002 基线。
### T002 Explain warm TP latency on the real dependency path

- [X] T002 建立可归因性能基线 (FR-003, SC-002).
  沿 Coordinator→Worker→Runner/DependencyIo→token 验证记录点与实际参与 rank。
  复用已有计时和解析器，缺失点只补必要计数或有界诊断。检查生产 CPU 运行没有逐调用
  profile、两 rank 资源配置与运行区间相符。完成匹配的短冷暖诊断，复现主瓶颈并冻结
  第一项可验证优化及反证标准，记录到同一结果。可比性或归因未闭合时继续定向诊断。
### T003 Improve the shared TP path and verify the gain

- [ ] T003 优化并验证通用 TP 路径 (FR-004/005, SC-003/004).

  1. 沿[完整累加轴候选](contracts/code-design.md#保留完整累加轴的-tp-候选)，核对原图
     分片规划、ONNX 子图组装、分片依赖接纳及 Worker 执行。将同一行为涉及的改动
     集中用 Waf 构建，在本机用现有 `tp-tests` 的真实 ORT/Named Data 路径检查缺片、
     错片、取消和清理，并覆盖共享路径的非 Qwen/非 INT4 回归。异步生命周期改动
     沿用[动态验证边界](plan.md#qualification-gates)。
  2. 安装同版候选，做两 Provider 的短冷暖运行。用未切分模型及原容差验证两轮完整 KV，
     核对实际 CPU 掩码、每端线程峰值和正常退出。若短跑失败，沿第一个失败边界修复后
     再做正式计时。另用短诊断核对同层 ORT 调用在互斥 CPU 集合上的实际在核重叠，
     用双方输入就绪及开算时间定位相差的来源。
  3. 按[测量计划](plan.md#measurement-protocol)冻结基线与候选，完成 R0 四轮暖态七对及
     单 Provider、PP 对照。计时使用 `--performance-only`。结束后用普通 token 输出和
     生产 journal 核对独立参考、checkpoint、连续状态及正常清理。
     记录配对改善、两个控制的退化和距 30 秒目标的差距。性能诊断复用
     [R0 时序对照](plan.md#r0-性能恢复顺序)和既有结果。

### T004 Rerun the CPU TP experiments after optimization

- [ ] T004 重跑 CPU TP 实验 (FR-006, SC-005).
  冻结 T003 的两份安装产物，沿显式本地 catalog/placement 和已安装 CLI 校验双
  Provider 布局。复用 R0 主行，按[本机复测矩阵](plan.md#post-optimization-tp-reruns)
  补跑 R1、R4、R5、R6 配对。记录实际 rank 资源和链路读回，比较双侧成功配对的
  延迟与依赖开销。对超时保留首个失败边界和清理回执，核对每个完成样本的独立参考。
