# Tasks: Persistent MiniNDN Qwen Partition Sweep

**Status**: Planned. 本次静态设计基于 [spec.md](spec.md) 的固定源码。验收范围以 [plan.md](plan.md) 为准。

- [ ] **T001 — One boot across layouts**. 在现有 preparation 和本地 cluster owner 中接入矩阵配置及串行有限 Requester。复用已装 Requester、Provider、Repo、Controller、Authority 和 MiniNDN facility。小型验收跑 OP → PP → TP → Hybrid 2+1 → PP，实查 PID/epoch、ACK、Selection、完整参考 token、复用材料、每案 drain 和最终回收。用相同生产入口验证至少一个缺失角色或失配计划，以及请求取消后的正常请求。保持普通 `cluster up` 兼容。验收失败时保留首个边界和对应修复证据。
- [ ] **T002 — Comparable per-request measurements**. 复用现有原生统计，接合真实 token、checkpoint 和传输事件，记录逐案 `tc` 配置、链路和资源数据。先验证 [全部布局与对照](plan.md#experiment-matrix) 的原生接纳，再实跑各代表布局至少一对请求，证明两个状态、例行网络切换、明确的采样口径、数据能按 ID 归属、缺失与真实零值可区分。同时核对安装和测试注册。用短运行估算完整批次的时间、驻留/磁盘高水位及审计日志大小。
- [ ] **T003 — One complete measured campaign**. 在同一冻结安装候选和单次 MiniNDN 启动下执行正式矩阵。核对每对请求的完整 token、checkpoint 和终态，不插补失败或未跑的单元。使用 [统一口径](plan.md#data-collection-and-comparison) 生成按区组的比较，交付可重算的逐请求记录、结果图表和收尾回执。

按 T001 → T002 → T003 验收。配置、入口、build 注册、C++ oracle 和收尾检查分别放在对应行为所在工作单元。每个工作单元只使用一份结果记录，包含命令、候选、证据、首个失败边界和实际结果。
