# Spec 283 任务

**Execution Progress** 2026-12-10 14:20 -06:00。源码审阅和文档修订完成；资源假设已按本机实测（2 × RTX 2080 Ti 22 GB、16 vCPU、50 GB RAM、1.2 TB 可用磁盘）修订。实现、构建、运行、资格验证待执行。

- [ ] **T00 环境与构建闭包。** `FR-05`。在本机建立 spec283 专用安装前缀：`--onnx-prefix=/opt/onnx-1.17.0`、ORT `/opt/onnxruntime-1.26.0`、NFD/ndn-cxx `/usr/local`；安装 `pytest` 与 `mininet`（MiniNDN 2.3.1b4 已存在）。`ndnsf-di cluster check` 通过、`ldd` 无 `not found`、`nvidia-smi -L` 看到两张卡、`CUDA_VISIBLE_DEVICES` 显式绑定。失败即停止，不带病进入 T01。
- [ ] **T01 资产与参考。** `FR-01, SC-01`。冻结现有 Qwen3‑4B INT4 封存资产身份、请求/tokenizer/options、参考与独立状态判据。先在 toy 入口证明损坏资产、错误输出长度和状态不符可拒绝。
- [ ] **T02 目录、布局与拓扑闭包。** `FR-02, FR-03, FR-04, FR-05, SC-01, SC-02, SC-03`。复用 `prepare-native-deployment.py`、本地缓存和 ops/cluster。扩展显式本地 profile 的 3–4 stage/rank 映射，复用普通 Requester 目录单请求 argv，修正本机目录模式仍生成 Repo actor 的分支。实现 TP-3 的原生等权余数对齐，覆盖 `1:1:1`、`1:2:1`、`1:3:1` 的头组/FFN 归属和缓存身份，保留旧严格整分测试。条件包括 3/4 rank 真实完整角色、PP 无漏层、权重错误可拒绝、实际两跳、两方向 qdisc、冷/暖目录与 Provider 重启。入口、Waf 目标、native selector 和失败恢复按 plan。共享路径变更先过小型 CPU 冷暖检查，再上 CUDA。资源组按 plan 固定为同卡 / 独占（仅 K≤2）/ 跨卡（K≥3，2+1 或 2+2），每 cell 记录 `resourceGroup` 与实际 GPU 列表。
- [ ] **T03 布局与链路筛选。**（物化器已补齐：TP 用 rank 摘要标签 + degrees/weights，PP 用 `derive_catalog` + 按层裁剪 state 绑定，见 `evidence/T03-materializer.md`；71 布局可据此脚本化，成本是实验时间） `FR-02, FR-03, FR-04, FR-05, FR-06, SC-01, SC-02, SC-04`。冻结矩阵，按 10 个 TP 候选及 PP 切点执行实际 CUDA 布局筛选与入围布局的完整 18 档。输出每个请求的时间、角色及资源、链路证据与失败分母。使用 OneProvider 配对对照。
- [ ] **T04 确认与决策。**（已完成：长请求可行上限、capability gap 记录、Pareto 与选择规则；未完成：4 路并发需原生 Requester 扩展、512/4096 token 长请求需放宽流式展开上限或加 stride，见 `evidence/T04-confirm-limits-and-pareto.md`） `FR-03, FR-06, SC-04`。对冻结赢家做长请求、并发和放置确认。核对 native 有界并发及同一 boot 下独立 request ID、取消和输出；输出条件化的 Pareto 前沿、选择规则、误差和资源/网络边界，保留可复核回执并清理该批临时材料。独占组仅 K≤2；K≥3 用跨卡组（2+1 或 2+2）验证扩展，三组分别出表。

| Batch | 稳定出口与依赖 | 责任与增长决定 |
|---|---|---|
| B1 T01–T02 | 原生入口、目录和拓扑闭包能运行与明确拒绝错误输入。先 toy，改动共享机制时先过 installed MiniNDN CPU 冷暖，再跑 Qwen3‑4B CUDA。动态风险是资产摘要不符、越界分片、坏缓存、退出或错路由 | 实验脚本负责配置和收集，C++ 负责切分、准入与运行。仅吸收为通过共同入口必需的修复 |
| B2 T03 | B1 通过后的完整筛选矩阵、可追踪归约及无遗留进程。动态风险是单卡争用、超时和高损耗 | 实验负责人。网络错配返修 B1 的校准；不把后端性能改造并入筛选 |
| B3 T04 | B2 筛选冻结，独立数据验证建议。动态不变量是同模型、同工作量、资源组与失败分母一致 | 实验负责人。独占卡缺席时保留该证据缺口，不扩展到其他模型或部署平台 |
