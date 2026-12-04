# Spec 275 · Qwen4-35B-A3B 本机 ONNX CPU 分布式推理

2026-12-04。设计基线 `Experimental@57bb4f1fc9346069516e7c358e4aba52625c64ad`。

## 目标与范围

在同一台开发机上，用 ONNX Runtime CPU 和 MiniNDN 的独立 Provider 运行真实 Qwen4-35B-A3B 文本模型。
以安装版 NDNSF-DI 的 **单 Provider FULL** 为基线，分别验收 **双 Provider PP** 和 **双 rank EP**。每种布局在同一个
会话中完成至少两次用户轮次，每轮至少覆盖一次 prefill 和两次 decode。第二轮在同一已授权布局上
延续各 Provider 的已提交状态。用同一个 FULL Provider 的全历史重放核对接续结果，并单独记录
正常接续时是否重算了旧前缀。

采用官方 `Qwen/Qwen4-35B-A3B@849378c8db0d4537b7c6731738147378729d8920` 的 **BF16 文本权重**，
保留 40 层、完整专家和 PLE 表。三种布局共用同源 BF16 外置权重，在 CPU 上按需展开为 FP32 计算，
采用贪心生成。文本权重字节数已按官方分片文件头核对，制备和运行的工作集按
[主机内存预算](plan.md#主机内存预算) 验收。视觉、音视频、MTP、GPU、Tiger、其它推理后端、
额外量化及 PP＋EP 混合部署留在本次范围之外。跨 Provider 消息使用现有的 NDNSF 验证、授权与保护。
用户暂停 DSV4.1017，实施队列切到本 Spec。DSV4 的历史资格和失败边界保留在 `spec273@4be4d502`。

## Toy 先行验证

全量 35B 之前先建立 **Qwen4-toy**：**层数保持 40 层**，并保持与 35B 相同的
layer-type 序列（每 4 层一个 QSA、其余 Gated DeltaNet）、第 1 层 PLE、四流
hyper-connection、256 experts/top-8 路由结构和 cut20。只缩小 hidden、head/head_dim、
intermediate、词表和 PLE 表规模。Toy 用于验证 PLE/HC/GDN/QSA/MoE 的 CPU 实现、
ONNX custom op、FULL/PP2/EP2 计划和两轮会话状态；它不替代 SC-1/SC-2/SC-3
的全量验收，也不产生 113 GB 权重依赖。

Toy 的固定形状见[执行契约](contracts/execution.md#qwen4-toy-形状)。Toy 通过前，
不启动 35B 的导出、全量 staging 或长时 CPU 推理；Toy 通过后才能用同一实现切换到
冻结的 35B 配置。

## 需求

- **FR-1 · 冻结真实模型并复用本机物料。** 固定源修订、工件摘要、tokenizer／模板、graph 和
  rank／区段闭包。Provider 用本机已认证的只读源缓存准备自己的角色，缺损坏块和错身份时拒绝。
  模型发布及拉取绕过 Repo，跨角色数据继续由实际 Producer 以受保护 Named Data 交付。
- **FR-2 · 使用真实 Qwen4 计算和状态。** 同一 ONNX CPU 路径实现 PLE、四路 gated residual、
  Gated DeltaNet、QSA、routed／shared experts 与词表输出。归一化路由、专家字节范围、位置和角色
  状态全部由冻结模型及计划决定。按角色、活动层及专家范围供数，PLE 先取行再转换。
- **FR-3 · 可区分的 PP 和 EP。** PP 切点暂定 20，两个 Provider 负责不相交的 20 层。
  EP2 把 256 个 routed experts 分为 `[0,128)` 和 `[128,256)` 两半；两 rank 对同一 top-8
  路由只计算本 rank 拥有的专家，使用现有 `CALL_SUBGRAPH`、`TENSOR_PARTIAL` 和 `SUM`。
  PLE、HC、attention 与 router 复制执行；shared expert 和残差在每个完整结果中只计一次。
  跨层状态与跨节点消息的配对见执行契约。
- **FR-4 · 使用既有会话。** 用现有 Request／ACK／Selection、placement、generation lineage、
  token feedback、opaque state 和 conversation 状态接续。保持 Qwen3、Wan 和 DeepSeek 的
  既有路由及工件身份。错误、取消或资源不足返回可诊断结果并排空，禁止提交部分状态。

## 验收

| 判据 | 必须观察到的结果 |
| --- | --- |
| SC-1 · 工件与单 Provider | 安装版 ONNX CPU 单 Provider 在本机预算内装载 40 层并完成冻结短会话，记录所有 token、每步 logits、切点与状态。用独立小张量用例验证算子和切分数学。坏摘要、错 rank 和超预算在首次影响行为的边界拒绝。 |
| SC-2 · PP2 | MiniNDN 两个 Provider 实际计算各自的层和状态。逐轮校验 20 层切点的四流激活、token／位置和实际 Named Data 生产消费，匹配同权重参考。 |
| SC-3 · EP2 | MiniNDN 两个 rank 对完整 40 层都有真实非空专家贡献。每一执行 epoch 的 40 个逻辑 MoE SUM 都有两个经验证的 rank 输入，两个 rank 都覆盖同一 top-8 路由但各自只计算本 rank 的 128 个专家，rank0 为唯一词表输出者。校验路由、专家范围、部分量和规约结果，最终逐步输出匹配同权重 FULL。 |
| SC-4 · 第二轮、失败与退出 | 每个布局两轮用户请求与各轮 decode 全部匹配，第二轮能证明同角色 lineage 接续。覆盖取消后迟到片段、缺失或错 rank 的部分量、状态接续失败和关闭后的零残留。模型 Repo 读写为零。 |
| SC-5 · 测量和隔离 | 用同机、同精度、同线程总预算的 FULL 作为基线，分别报告准备、TTFT、decode 和数据交付。制备及各布局的同机进程组峰值均按内存预算验收，NVMe 读量和跨角色 wire bytes 可对账。Qwen3 dense 的 PP／TP 及 Wan 代表性生产入口维持原输出与后端。 |

[实施计划](plan.md) · [执行契约](contracts/execution.md) · [任务状态](tasks.md)
