# Spec 273 · MoE 与 1017 全量量化交付任务

## Execution Progress

| 任务／详情 | 状态 | 依赖 | 证据与剩余验收 | Updated |
| --- | --- | --- | --- | --- |
| [T50 预置 GGUF 物料](#t50--文件物料) | DONE | — | 六文件 v2 索引已封存。315469／315470 分别验证 189,873,564,704 字节和 138,238,967,104 字节的角色物料、新进程重开和释放。[原生制备证据](evidence/t50-gguf-index-parser.md#bounded-native-staging-and-fresh-reopen-2026-12-02) | 2026-12-02 23:48 -06:00 |
| [T51 MoE 执行及稠密隔离](#t51--会话和混合执行) | DONE | T50 | 原生 CPU／CUDA 小模型、双节点小模型、MiniNDN 取消排空及 Qwen／Wan 稠密对照通过。[安装版执行和回归](../../Experiments/TigerCluster/docs/t52-static-gate.md#gate-2--execute-the-actual-call-chain) | 2026-12-02 23:48 -06:00 |
| [T52 真实 1017 全量文本部署](#t52--tiger-全量资格) | IN_PROGRESS | T51 | 独立 CPU 参考 315512 已核验三轮。当前候选为 render 315980 / job 315986（RTX5000、itiger08+itiger10），已完成两次请求且节点清理为零；前一候选 315908/315914 已被取代。当前首个未闭合边界是 oracle 数值：候选 token `[11111,16,223]` 对参考 `[11111,16,1]`，layer-0 routed weights 约 4.3e-4 对 1e-6 容差。[冻结配置和完整回执](../../Experiments/TigerCluster/docs/t52-static-gate.md#full-model-qualification) | 2026-12-03 17:53 -06:00 |

## 旧任务关闭

2026-12-01 21:21 -06:00。按用户决定，[旧全量任务登记表](../../results/spec273-canonical/scope-before-local-toy/tasks.md)
中的 33 项 `T01`–`T43`（含所有带后缀条目）统一关闭，处置为 **CLOSED · SUPERSEDED**，不再进入
执行队列。旧的临时集成事项随该计划归档。本机 CPU toy 工作继续按 [Spec 274](../274-deepseek-v41-toy/tasks.md)
自己的验收表执行。

关闭原因是设计已被取代。归档状态、失败边界和测量保留原意，关闭记录不产生通过结果。新版只执行
上表 T50–T52，按 C16 重新验收其行为。

## 实现与验证单元

T50–T52 按[本机资源分工](plan.md#本机-cpu-和内存怎样参与)使用开发机与 iTiger 的资源。

### T50 · 文件物料

- [x] **已验收。** 现有部署制备入口调用原生的 GGUF 清点与逐角色文件制备；在 Waf
  注册适用的 C++ 工件检查 fixture。用独立的上游工具对照真实量化数据内选定 expert 块的 offsets、
  类型和解码。用原生的文件校验入口检查缺 shard、越界、损坏、错角色和新进程重开。
  Design binding: [生产调用链 1–3、文件身份和独立验收](contracts/deepseek-v41-full.md#生产调用链与类级改动)。
  物料接口已使用 v2 索引和原生读回。可信源清单已逐文件核验时，角色清单复用本次生成并固定摘要的
  v2 索引。安装版通过了有源与仅有固定索引的等价检查及错误摘要拒绝。真实六文件已封存并核对摘要。作业 315469/315470 验证两段节点 staging、独立重开和作业临时目录释放。
### T51 · 会话和混合执行

- [x] **已验收。** 维护 `di-native-requester`、`di-native-provider` 原生入口。
  小工件 C++ 生产路径测试覆盖三层供数、CPU/GPU 专家同语义、受保护结果、超时取消、并发读取合并
  与 lease 释放。按原配置跑 Qwen 和 Wan 代表性回归。共享路径的改动遵循 AGENTS 的本机 CPU 冷暖
  与安装验收门，然后才进真实 Tiger 设备检查。
  Design binding: [生产调用链 3–6、状态与资源](contracts/deepseek-v41-full.md#生产调用链与类级改动)。
  CPU／CUDA 后端 ABI 和 Selection 已接线，安装候选的实际 H100 MoE 数值和两种预算拒绝通过。
  匹配稠密回归已完成三组，实际 runner、输出和启动/吞吐结果见 [T52 现有回执](../../Experiments/TigerCluster/docs/t52-static-gate.md#gate-2--execute-the-actual-call-chain)。
  安装版作业 315458 经授权运行同节点 CUDA Stage0 和 CPU Stage1，每次三轮均与独立参考匹配。
  两段 staging 与新进程重开通过，交付字节对账，模型 Repo 零调用，停止后临时角色目录已释放。
  本机安装版 MiniNDN 注入 SIGTERM，两角色确认 fence 和 drain，无取消请求输出与 decode 提交。
  同一 boot 随后两次正常请求全部通过。Requester 修复已提交为 `9607c19a`。
  iTiger 作业 315461 构建该提交的 SIF，315462 验证安装入口与原生请求输入。315472 在新版 SIF 上
  运行混合小模型的两次请求，逐轮参考匹配，角色清理为零。安装版 Qwen hybrid 的两次 32-token 请求
  和 Wan PP 的冷暖视频对照均复测通过。全量资源与跨节点结果仍在 T52 验收。
### T52 · Tiger 全量资格

- [ ] **全量端到端。** 用安装版原生入口、当前作业真实 allocation 和同 GGUF 的独立 oracle，
  在满足 [iTiger 提交前静态门](plan.md#itiger-提交前静态门)后，跑覆盖全部 40 层的闭合 PP 短多轮
  冷暖验收，并对账内存、磁盘、跨节点张量、Repo 计数和自然退出。上机手推与实测证据记在同一 T52
  结果记录。无法闭合调用或安装工件时，记录首个未闭合边界，暂停推理提交与启动。
  Design binding: [上机手推](contracts/deepseek-v41-full.md#itiger-上机前调用链手推)与
  [独立验收](contracts/deepseek-v41-full.md#独立验收)。
  当前候选作业 315986 绑定 render 315980（RTX5000、itiger08+itiger10），切点为 20；
  两次请求已完成，但 oracle 仍在 layer-0 routed weights 拒绝。原 315568/315914
  候选已被取代。两段分别从各自的作业内 NVMe
  完成复制与独立重开，再只读挂载。比较器使用同一冻结量化工件的参考 315512，为每次独立请求核对
  一次 prefill 和两次 decode。保留候选实际结果与参考的逐轮差异，再对账设备／主存峰值、NVMe 读量、
  激活与反馈字节、模型 Repo 零读写及自然退出。

  315505 在固定角色名字、315535 在 Stage0 Engram 工作区、315581 在 Slurm GPU step 启动时分别
  首次失败。各自修复、峰值口径和重试依据保存在
  [同一 T52 回执](../../Experiments/TigerCluster/docs/t52-static-gate.md#full-model-qualification)。
  315591 只验证新 Ops wheel 的 CPU／GPU 绑定和安装版小模型。315568 使用旧冻结 wheel；
  315909 在角色证书初始化后被 `sacct` 记账超时错误取消，已记为新的首个监控边界。
  修复后的 liveness 逻辑在 `sacct` 不可达但 `squeue` 仍有该作业时保留 ACTIVE，不再误取消。

## 文档与源码复审

2026-12-02 23:48 -06:00。以 `spec273@ce5d8966` 和已冻结的 T52 候选为基线，复查
[生产入口、角色契约与独立验收](contracts/deepseek-v41-full.md#生产调用链与类级改动)。前次
2026-12-01 的“尚未接线／尚未放行”是当时状态。历史官方量化链保留在 C11–C15，当前范围为 C16。
本次表格时间表示文档复审时刻，实际作业时刻见各回执。

工作流检查继续记录未安装的 `speckit-audit` 入口及个人 skill 副本差异。`constitution.md`
是模板，架构阅读索引为空缺。当前审查以 `AGENTS.md`、实际源码和 T52 回执为准。
