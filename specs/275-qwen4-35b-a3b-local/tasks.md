# Spec 275 · 任务

## Execution Progress

| 任务／详情 | 状态 | 依赖 | 证据与剩余验收 | Updated |
| --- | --- | --- | --- | --- |
| [T00 · Toy 合同与两轮会话](#t00--toy-合同与两轮会话) | IN_PROGRESS | — | 40 层同构 toy 图、PP cut20、EP 单层/40 层结构循环已跑通；待独立参考、NDNSF-DI 角色计划和 MiniNDN。 | 2026-12-04 05:48 -06:00 |
| [T01 · 冻结物料和 CPU FULL](#t01--冻结物料和-cpu-full) | BLOCKED | T00 | 33 个 BF16 shard 已下载并通过 SHA256 校验；完整 PyTorch 前向已取得 logits/80.6 GB RSS；待 Toy 合同、ONNX 工件和 FULL 候选验收。 | 2026-12-04 06:02 -06:00 |
| [T02 · PP 与会话](#t02--pp-与会话) | BLOCKED | T01 | 已核算 cut20 两段权重并定位现有会话接续；待 T01 工件和安装版双段验证。 | 2026-12-04 03:09 -06:00 |
| [T03 · EP 与全量对照](#t03--ep-与全量对照) | BLOCKED | T02 | 已核对 BF16 专家切片轴和 SUM 端口；待实际双 rank 贡献、状态和峰值。 | 2026-12-04 03:09 -06:00 |

### T00 · Toy 合同与两轮会话

- [ ] 按 [toy 形状](contracts/execution.md#qwen4-toy-形状)建立 **40 层同构**、
  hidden 64、256 experts/top-8、词表 256、PLE 1,024 行的构造权重和 tiny 独立参考；
  层类型、PLE 层、四流 HC、PP cut20 和 EP 128+128 与 35B 相同，只缩小规模；只复用
  `qwen4` C++ helper，不引入第二个推理后端。
- [ ] 用同一 entry/custom-op domain 跑 FULL、PP2 cut20、EP2 256→128+128；每布局两轮
  用户请求，每轮 prefill + 2 decode；FULL 全历史重放作为唯一参考。
- [ ] 覆盖负例：错 PLE 行/shard、缺/重复 EP rank partial、缺 GDN conv/recurrent
  状态、QSA 空 block/尾部、错 PP cut/M-RoPE 轴、两轮 lineage 错误。
- 通过标准：FULL/PP2/EP2 的 token/logits/状态一致，两轮重放一致，自然退出；
  toy 通过才允许进入 T01 的 35B 物料。Toy 结果不作为 SC-1/2/3 全量证据。

### T01 · 冻结物料和 CPU FULL

- [ ] 用本机 ORT 1.26.0 的 CPU runner 检查 BF16 外置权重、按需 FP32 展开、PLE gather/EOS、四流
  residual、Gated DeltaNet、QSA 和两份 MoE 部分量；PP 切点载荷必须含 `ple_input_ids`
  与 `position_ids[4,T]`。
- [ ] 已完成的 native 契约：`ExternalBf16RowsRequireCastBeforeCpuMatMul`（BF16
  external Gather/Cast 可用，BF16 MatMul 无 CPU kernel）和
  `Qwen4PleNgramIdsMatchFrozenLayerOneFacts`（PLE/HC/MoE/GDN/QSA/mRoPE 组件样例）。
  完整 CPU 小图、真实权重、ONNX entry 和峰值仍待验证；详见
  [T01 探针](evidence/t01-ort-bf16-probe.md)。
- [ ] 资产前置未满足：Qwen4 33 个 safetensors 共 113,646,523,896 B，当前网络约
  1 MB/s；torch/ONNX 导出工具链未就绪。已停止不完整下载，T01 不得标记完成。

### T02 · PP 与会话

- [ ] 从 T01 冻结的同一套权重和索引生成 cut20 两段只读 closure，保持 QSA/recurrent/PLE state 在各自的层。
  使用新进程复核、实际 Selection、受保护激活与终端反馈。让已安装的 MiniNDN 两 Provider 运行
  完整文本模型。
- [ ] 用跨请求的 append 对照证明第二轮使用已提交状态，验证重复接受、少一段状态、晚到包及提交前
  取消，要求无新后继提交和全部进程清理。验证每轮 logits/token、切点 tensor、Producer 名字、
  模型 Repo 零读写和整组 CPU／内存峰值／读字节。
- 设计绑定见 [FULL 与 PP2](contracts/execution.md#full-与-pp2)。验收使用 C++ 检查和
  `tests/minindn/` 中新增的宿主编排，复用现有 installed cluster 入口。

### T03 · EP 与全量对照

- [ ] 在一个维护中的 CPU 计划里绑定 EP2 的 40 层 rank 范围、物料和细粒度依赖。鉴别每轮每层每 rank
  的 typed partial 与目标 SUM。用原生夹具证明共享专家和残差单次相加、cache lease 回收，以及错 rank、
  缺贡献、BF16 权重范围错位、状态错 lineage 等错误具体失败。
- [ ] 本机 MiniNDN 按冻结的两轮前缀和同一总线程预算跑真实 EP2，与 T01／T02 同口径比较。
  在相同安装候选回归 Qwen3 dense 的 PP／TP 及 Wan。按整组内存预算验收，记录耗时、NVMe、wait 和
  网络字节。分开保存正确性和正式计时，检查正常退出及无缓存越界。
- 设计绑定见 [EP2](contracts/execution.md#ep2)、[EP2 rank 契约](contracts/ep2-qwen4-toy.md)和 [验收](spec.md#验收)。跨角色 SUM 与 request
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
  `ndnsf.qwen4` 注册最小 CPU 自定义算子，并显式暴露每层状态。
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


### 2026-12-04 Attention 独立验证

q_proj 输出按 head 拆 q/gate 后，Attention vs PyTorch maxabs=3.73e-9；
HcMix/PLE/MoE/GatedDelta/Attention 均已独立对齐。


### 2026-12-04 QSA selection

新增 QsaSelectRope，8/9 token 两个 PyTorch 选择用例一致；QsaProject 的 raw key
归一化仍需调整。


### 2026-12-04 QsaProject

QsaProject 已改为只 norm/rope query，raw key 直接输出；native 测试通过。


### 2026-12-04 整层 GDN 对比

layer0（HC+GDN+MoE）整层 custom-op 图 vs PyTorch maxabs=3.49e-10。


### 2026-12-04 整层 full-attention 对比

layer3（HC+Attention+MoE）整层 custom-op 图 vs PyTorch maxabs=1.19e-7；
两种层型均已整层对齐。


### 2026-12-04 4 层 toy 整栈

4 层（含 PLE、GDN、full attention、MoE）custom-op 图 vs PyTorch maxabs=1.29e-5。


### 2026-12-04 40 层 toy 整栈

40 层（30 GDN+10 full、PLE、HC、MoE）custom-op 图 vs PyTorch maxabs=2.50e-5。


### 2026-12-04 toy catalog 加载失败边界

NativeRequestCatalog::load 对 40 层 toy 图先报 source limit，改 8MiB 后报
initializer payload invalid；需处理空/BF16 initializer。


### 2026-12-04 toy catalog FULL

40 层 toy ONNX 通过 NativeRequestCatalog::load，FullModel 覆盖 244 节点；
根因是大 F32 initializer 使用 float_data，改为 raw_data。


### 2026-12-04 toy PP2 计划

加入 cut Identity + value_info 后，ONNX_SOURCE component 模式成功加载 Prefix/Suffix
两角色；EP2 设计已改为专家并行，仍待实现 expert-range partial/role plan。


### 2026-12-04 toy catalog 文件

qwen4-toy-catalog.json 通过 NativeRequestCatalog::load（284节点/FullModel），
测试 RequestCatalogLoadsQwen4ToyCatalogFile 通过；fixture adapter，非生产部署。


### 2026-12-04 GDN 两轮状态

custom op state 两步接续与 PyTorch 一致（输出 ~4e-9，最终 recurrent 2.33e-10）。


### 2026-12-04 Attention 两轮 KV

custom op KV 两步接续与 PyTorch 一致（y1 3.73e-9，y2 2.10e-9）。


### 2026-12-04 PLE context

新增 PleNgramContext，两步 ids 与 PyTorch 完全一致；仍需接入整图 state。


### 2026-12-04 4层 stateful 两轮

4 层图暴露全部 GDN/Attention/PLE 状态，两步输出 1.29e-5 / 1.09e-5。


### 2026-12-04 40层 stateful 两轮

40 层全状态两步与 PyTorch 一致（2.50e-5 / 1.43e-5）。


### 2026-12-04 ONNX state contract

ONNX_SOURCE catalog state mapping 生成 candidate state contracts，4 层 stateful
catalog 加载测试通过。


### 2026-12-04 布局设计修正

TP2 改为 EP2（expert parallel），rank 专家范围 [0,128)/[128,256)；不再要求
tensor_parallel ONNX 布局。实现仍需 expert-range partial/role plan。


### 2026-12-04 EP2 expert partial

新增 MoeExpertPartial，按 expert range 输出 partial；native 与 full routed 一致。


### 2026-12-04 prefill T>1

GatedDelta T=2 maxabs 7.45e-9；Attention T=2 maxabs 5.59e-9（恒等 RoPE）；
逐 token M-RoPE 仍待接入。


### 2026-12-04 审计 AUD-5df251cf 处置

修正 manifest/indexer/PLE 行数、T03 锚点、EP2 shared expert 表述；D1/D2/D3(QSA)/D7/D8 仍开放。


### 2026-12-04 EP2 SUM 校验

新增 qwen4MoeSumChecked，合法/重复 rank/错 epoch native 测试通过；待接入 DI 与 NDN。


### 2026-12-04 EP2 BF16 partial

新增 MoeExpertPartialBf16，按专家/通道读取 BF16，native 与 full routed 一致。
