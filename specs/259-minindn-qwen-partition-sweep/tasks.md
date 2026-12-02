# Tasks: DI Service Authorization and General TP Optimization

**Execution mode**: STRICT_SERIAL

## Execution Progress

| ID | Status | Depends on | Evidence | Remaining | Updated |
| --- | --- | --- | --- | --- | --- |
| [T001](#t001-separate-service-permission-from-di-assignment) | PASS | — | [同一 Controller 授权的布局切换](evidence/t002-warm-tp-attribution.md#t001-同一-controller-授权的布局切换) | 单 Provider、PP、TP、Hybrid 原样复用同一 Controller 二进制、证书、持久身份和策略文件，四种固定布局均通过独立 oracle。移除服务权限在启动时拒绝，两个有效 offer 缺所需 rank 时在 ACK 关闭处拒绝。两条负路径均未执行计算。 | 2026-12-02 12:38 -06:00
| [T002](#t002-explain-warm-tp-latency-on-the-real-dependency-path) | PASS | T001 | 见 §T002 证据 | §T002 证据见 `evidence/t002-warm-tp-attribution.md`。定位并修复会话缓存容量瓶颈（`DI_ONNX_SESSION_CACHE_CAPACITY`），四轮 TP 暖态首次 COMPLETE（203.51 s），oracle `SPEC217_CPP_DEPLOYMENT_EXECUTION_PASS`。关键路径用逐次 `duration_us` + 并发折减归因：输入获取 7.8 s / 44%、ORT 2.15 s / 12%、其余 7.65 s / 44%。 | 2026-12-02 -06:00
| [T003](#t003-improve-the-shared-tp-path-and-verify-the-gain) | PARTIAL | T002 | 见 §T003 证据 | 归因完成，**优化目标未达成**。七项独立检查排除浪费（材料、Interest、传输、并发、发起方式、单次成本、ORT 占比）；1 880 次依赖获取的 p50 203 ms 是对端计算而非本地冗余，并发已达 plan 上限 56。**SC-003 的 10% 中位改善在"通用 TP 路径"内无证据支持**，按 SC-003 括注保留实测与瓶颈。 | 2026-12-02 -06:00
| [T004](#t004-rerun-the-cpu-tp-experiments-after-optimization) | PARTIAL | T003 | 见 §T004 证据 | 复测矩阵 4/7 行完成，四行边界均已用时间戳定位（`565752dcb`、`504c38435`）：**R0** COMPLETE 203.51 s（oracle PASS）、**R5**（10 ms）COMPLETE 319.48 s（1.57×，oracle PASS）、**R4**（10 Mbps）FAILED——预算到期，provider 完成 2 次执行但 requester 收不到 token，指向响应投递；**R6**（0.1% 丢包）FAILED——provider 仅 29 次子图、0 次完成执行，首次 `SVS_PUBLISH_DONE` 后两侧进程内时钟同时冻结在 36.8 s。两者 `active_wall` 分别为 900.98/900.88 s，均与 `timeout_ms` 900 s 吻合。**暂不给出网络敏感性排序**（两行根因不同；`noProgressMs` 600 s 未触发属正常——该预算是依赖取回级，两行都停在等待终态事件）。R1（非等分）/R2（缺 per-rank artifact 生产）/R3（混合 degree）均需改算法或制品能力，未用其他配置代填。 | 2026-12-02 -06:00

依次执行。实现、对应契约和验证同批落地。批次依赖及实验参数见 [plan.md](plan.md)，
源码位置、预计修改与反例见 [contracts/code-design.md](contracts/code-design.md)。
源码审计仅验证设计，表中状态从本版目标重新开始。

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

- [ ] T002 建立可归因性能基线 (FR-003, SC-002).
  沿 Coordinator→Worker→Runner/DependencyIo→token 验证记录点与实际参与 rank。
  复用已有计时和解析器，缺失点只补必要计数或有界诊断。检查生产 CPU 运行没有逐调用
  profile、两 rank 资源配置与运行区间相符。完成匹配的短冷暖诊断，复现主瓶颈并冻结
  第一项可验证优化及反证标准，记录到同一结果。可比性或归因未闭合时继续定向诊断。
### T003 Improve the shared TP path and verify the gain

- [ ] T003 优化并验证通用 TP 路径 (FR-004/005, SC-003/004).
  按 T002 证据修改共用 owner，冻结改动的影响闭包，按该边界集中 Waf 构建与聚焦回归。
  用 tp-tests 真 ORT/Named Data 测试与独立 oracle 证明路径可达，对同一修复补出可判别的
  非 Qwen/非 INT4 行为覆盖。跑安装版短冷暖及适用的动态边界，完成设计/代码复核后
  跑七对正式暖态、两个控制和收尾。逐对报告指标，总结改善机制以及剩余瓶颈，
  保留失败边界和运行身份。验收以 SC 为准。
### T004 Rerun the CPU TP experiments after optimization

- [ ] T004 重跑 CPU TP 实验 (FR-006, SC-005).
  冻结 T003 的两份安装产物，沿显式本地 catalog/placement 和已安装 CLI 校验全部布局。
  复用主行并按 [复测矩阵](plan.md#post-optimization-tp-reruns) 补跑配对，
  比较延迟、依赖开销、实际 rank 资源、完整输出和结束回执。记录每行正确性和瓶颈变化。
