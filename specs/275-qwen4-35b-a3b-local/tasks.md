# Spec 275 · 任务

## Execution Progress

| 任务／详情 | 状态 | 依赖 | 证据与剩余验收 | Updated |
| --- | --- | --- | --- | --- |
| [T01 · 冻结物料和 CPU FULL](#t01--冻结物料和-cpu-full) | READY | — | 已选定官方 BF16 文本权重并核对全部分片头。待 ORT CPU 小图、BF16/外部文件、完整工件复核和单 Provider FULL 验收。 | 2026-12-04 02:28 -06:00 |
| [T02 · PP 与会话](#t02--pp-与会话) | NOT_STARTED | T01 | 已核算 cut20 两段权重并定位现有会话接续；切点载荷已补 M-RoPE 与 `ple_input_ids`。待从 T01 工件派生角色并做安装版双段验证。 | 2026-12-04 02:28 -06:00 |
| [T03 · TP 与全量对照](#t03--tp-与全量对照) | NOT_STARTED | T02 | 已核对 BF16 专家切片轴、同机权重规模和 SUM 端口。待验证实际双 rank 贡献、状态和峰值。 | 2026-12-04 02:28 -06:00 |

### T01 · 冻结物料和 CPU FULL

- [ ] 用本机 ORT 1.26.0 的 CPU runner 检查 BF16 外置权重、按需 FP32 展开、PLE gather/EOS、四流
  residual、Gated DeltaNet、QSA 和两份 MoE 部分量。先验证 BF16 initializer + `Gather`/`Cast`
  的实际 CPU kernel 和峰值，并确认外部文件合并后不超过 `NATIVE_ONNX_MAX_EXTERNAL_FILES=64`；
  PP 的切点载荷必须含 `ple_input_ids` 与 `position_ids[4,T]`。
  **已完成首个探针并登记 native test**：`ExternalBf16RowsRequireCastBeforeCpuMatMul`
  证明 external BF16 `Gather`+`Cast` 可用，BF16 `MatMul` 在 ORT 1.26 CPU 无 kernel；
  必须在专家/行选择后再 Cast。记录见
  [T01 ORT BF16 探针](evidence/t01-ort-bf16-probe.md)。完整 CPU 小图、QSA/DeltaNet 和峰值
  仍待验证。
  **PLE n-gram 索引、BF16 行 gather、128 shard 布局、短卷积、grouped RMSNorm、
  key/query gated value、F32 linear、完整 PLE 层组合已实现并过 native test**：
  `Qwen4PleNgramIdsMatchFrozenLayerOneFacts` 覆盖 3 token/48 索引、非法配置、空输入、
  3×4 BF16 表 gather、`1250028×128` shard 边界/越界映射、kernel4/dilation3/SiLU
  卷积与状态更新、PLE norm/gate、2×2 linear，以及 1 token/1 stream/1 hidden 的完整
  PLE 层样例（`11.6969366`，状态 `[0,...,0,1]`）。真实 PLE 表、投影权重和 ONNX entry
  仍待完成。
  **资产前置未满足**：Qwen4 33 个 safetensors 共 113,646,523,896 B，当前网络约 1 MB/s，
  本轮无法完成下载；torch/ONNX 导出工具链也未就绪。已停止不完整下载，T01 未标记完成。
  **已完成首个探针并登记 native test**：`ExternalBf16RowsRequireCastBeforeCpuMatMul`
  证明 external BF16 `Gather`+`Cast` 可用，BF16 `MatMul` 在 ORT 1.26 CPU 无 kernel；
  必须在专家/行选择后再 Cast。记录见
  [T01 ORT BF16 探针](evidence/t01-ort-bf16-probe.md)。完整 CPU 小图、QSA/DeltaNet 和峰值
  仍待验证。
  **PLE n-gram 索引、BF16 行 gather、128 shard 布局、短卷积、grouped RMSNorm、
  key/query gated value、F32 linear、完整 PLE 层组合已实现并过 native test**：
  `Qwen4PleNgramIdsMatchFrozenLayerOneFacts` 覆盖 3 token/48 索引、非法配置、空输入、
  3×4 BF16 表 gather、`1250028×128` shard 边界/越界映射、kernel4/dilation3/SiLU
  卷积与状态更新、PLE norm/gate、2×2 linear，以及 1 token/1 stream/1 hidden 的完整
  PLE 层样例（`11.6969366`，状态 `[0,...,0,1]`）。真实 PLE 表、投影权重和 ONNX entry
  仍待完成。
  **资产前置未满足**：Qwen4 33 个 safetensors 共 113,646,523,896 B，当前网络约 1 MB/s，
  本轮无法完成下载；torch/ONNX 导出工具链也未就绪。已停止不完整下载，T01 未标记完成。用独立计算式校验 gate/up/down、路由、
  共享专家与前后缀状态。缩小 QSA 预算以触发稀疏选择，并检查算子执行计划与内存快照。
  以首个失败边界决定是否补 NDNSF C++ CPU 自定义算子。随后冻结 ONNX 工件、tokenizer、模板和短输入。
- [ ] 接通 source-only catalog、C++ provider factory 与 FULL runner，先实现本模型的请求内 state
  handle 及同 Provider 的 conversation promote、restore 和 release。测试坏块、错误模型、超预算
  和取消。用已安装的 `DI_NativeRequester`、`di-native-provider` 和原生比较器取得单 Provider
  FULL 的两轮逐步输出和全历史重放结果。分开记录制备和运行的内存峰值并按
  [主机内存预算](plan.md#主机内存预算)验收。
- 设计绑定见[文件、放置、物料和 runner](contracts/execution.md#当前调用链与改动)和
  [类级职责](contracts/execution.md#类与数据所有权)。构建、安装、测试同一候选。物料范围和
  张量/尺寸检查使用现有 native unit target 并登记实际 selector。

### T02 · PP 与会话

- [ ] 从 T01 冻结的同一套权重和索引生成 cut20 两段只读 closure，保持 QSA/recurrent/PLE state 在各自的层。
  使用新进程复核、实际 Selection、受保护激活与终端反馈。让已安装的 MiniNDN 两 Provider 运行
  完整文本模型。
- [ ] 用跨请求的 append 对照证明第二轮使用已提交状态，验证重复接受、少一段状态、晚到包及提交前
  取消，要求无新后继提交和全部进程清理。验证每轮 logits/token、切点 tensor、Producer 名字、
  模型 Repo 零读写和整组 CPU／内存峰值／读字节。
- 设计绑定见 [FULL 与 PP2](contracts/execution.md#full-与-pp2)。验收使用 C++ 检查和
  `tests/minindn/` 中新增的宿主编排，复用现有 installed cluster 入口。

### T03 · TP 与全量对照

- [ ] 在一个维护中的 CPU 计划里绑定 TP2 的 40 层 rank 范围、物料和细粒度依赖。鉴别每轮每层每 rank
  的 typed partial 与目标 SUM。用原生夹具证明共享专家和残差单次相加、cache lease 回收，以及错 rank、
  缺贡献、BF16 权重范围错位、状态错 lineage 等错误具体失败。
- [ ] 本机 MiniNDN 按冻结的两轮前缀和同一总线程预算跑真实 TP2，与 T01／T02 同口径比较。
  在相同安装候选回归 Qwen3 dense 的 PP／TP 及 Wan。按整组内存预算验收，记录耗时、NVMe、wait 和
  网络字节。分开保存正确性和正式计时，检查正常退出及无缓存越界。
- 设计绑定见 [TP2](contracts/execution.md#tp2)和 [验收](spec.md#验收)。跨角色 SUM 与 request
  状态的统计和检查均绑定原生生产路径。

## 本轮审查记录

以 `Experimental@57bb4f1f` 的 `NativeRequestCatalog`、`NativeExecutionPlanJson`、
`NativeRunnerPreparation`、`ProviderRoleWorker`、`NativeEpochCoordinator`、
`Conversation` 和 Waf 登记为准。只读核对官方索引及冻结修订的 33 个 HTTP Range 文件头，
匹配 1,466 个原始张量。索引 SHA-256 为
`0e83dee470bca51ebfd44394ac57cd7136e3ce497660af7c47c171348242e947`。
用 `free -b`、`df -h .`、`lscpu` 和安装头文件复核预算输入。完整权重、CPU 小图、产品构建和
MiniNDN 运行待验收。

本轮审计修正：

- PP2 的激活 payload 已从错误的 `position_ids[T]` 改为 Qwen4 的 M-RoPE
  `position_ids[4,T]` 并显式携带 `ple_input_ids[T]`；Stage1 的 QSA 需要完整位置历史。
- Qwen4 的 Gated DeltaNet/QSA indexer 不能整体静态导出；T01 先以小图验证，必要时按
  `com.ndnsf.qwen4` 注册最小 CPU 自定义算子，并显式暴露每层状态。
- PLE 的 128 个 ngram shard 与 `NATIVE_ONNX_MAX_EXTERNAL_FILES=64` 冲突；T01 的物料
  制备必须合并/重排到不超过 64 个外部文件，同时保留逐张量范围。
- Strata 的 Qwen4 支持是 GPU/GGUF 路径，只作为 trunk/PLE 分离和专家聚合的参考；不作
  本机 CPU 参考或 oracle。参考其 Q8/PLE/3×32GB 社区证据，但不复用其 kernel/GGUF/MTP。
- `T01` 的首个验收仍是单 Provider FULL 两轮；`T02`/`T03` 不得在 FULL 数值和状态通过前
  以性能或“能出 token”替代。
本机 `.agents/skills/speckit-audit` 入口缺失，本设计直接使用仓库随包技能。
Context Mode CLI 和项目索引亦缺失。本地活动入口已切到 275，Context Mode 健康检查仍待它自身的安装和索引。
DSV4.1017 已暂停。作业 315986 已退出，最后两次请求的数值差异仍记录在
`spec273@4be4d502`，未发现运行中的 DSV4.1017 作业。
