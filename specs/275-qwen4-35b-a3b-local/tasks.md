# Spec 275 · 任务

## Execution Progress

| 任务／详情 | 状态 | 依赖 | 证据与剩余验收 | Updated |
| --- | --- | --- | --- | --- |
| [T00 · Toy 合同与两轮会话](#t00--toy-合同与两轮会话) | IN_PROGRESS | — | rank-local BF16 和 QSA mask 已有局部验证。当前动作是让原生 catalog 生成一层有状态 EP2 候选，并核对两 rank 物料与 SUM slots。 | 2026-12-04 11:38 -06:00 |
| [T01 · 冻结物料和 CPU FULL](#t01--冻结物料和-cpu-full) | NOT_STARTED | T00 | 等 Toy 通过。核对本机 BF16 缓存并制备完整 ONNX，再做本机 FULL；历史 Tiger 结果仅供参考。 | 2026-12-04 11:38 -06:00 |
| [T02 · PP 与会话](#t02--pp-与会话) | NOT_STARTED | T01 | 已核算 cut20 权重并定位会话接续。待以 T00 的同一流程验证 35B 双段。 | 2026-12-04 11:38 -06:00 |
| [T03 · EP 与全量对照](#t03--ep-与全量对照) | NOT_STARTED | T02 | 已核对 BF16 专家轴和 SUM 端口。待用 T00 的同一契约完成 35B 双 rank 资格和峰值复核。 | 2026-12-04 11:38 -06:00 |

### T00 · Toy 合同与两轮会话

- [ ] **当前动作。** 从 `NativeRequestCatalog::load` 的真实入口开始，用一层 stateful GDN/MoE
  小夹具表达两个 EP rank。新增最小候选生成和原生断言，验证本地专家范围、每 rank 状态映射、
  两个不同来源的 SUM slots 和错范围拒绝。复用现有 V3 step/edge 格式，在 Waf 的
  `unit-tests` 目标下运行 `Spec233OnnxSource` 的新增原生用例。
  [catalog 到会话调用链](contracts/execution.md#当前调用链与改动)
- [ ] 把该候选沿同一链接到 `MoeExpertPartialBf16Local`，接通
  `QsaSelectRopeMask` 到 attention 和历史位置状态。沿 40 层图核对全局 ID 到局部索引、有效零部分量、
  非退化路由、多 token prefill／append 和逐步状态。走真实 ACK/Selection、两个 rank 的 Data 准入、
  SUM 和会话提交。绑定安装版 custom-op 库及摘要。验证错库、重复／错误／缺 rank、错层／epoch／lineage、
  取消和清理。 [专家契约](contracts/ep2-qwen4-toy.md) · [状态端口](contracts/execution.md#onnx-子图物料与状态端口)
- [ ] 从 [Toy 形状](contracts/execution.md#qwen4-toy-形状)生成一套可复现非退化资产，
  通过维护的宿主 renderer 形成 `ndnsf-di-deployment-v1`。准备 source-cache、catalog、tokenizer、
  generation options、Provider/Authority/Requester 和测试证书。所有输入和证书均在本机生成。
  同步校验 40 层、合法 toy EOS、
  足以容纳两轮的上下文和真实存在的 ONNX 文件。EP fixture 按张量用一次 RNG 生成不同元素，
  并断言路由覆盖两个 rank，解决当前逐元素重复设置同一随机种子的问题。用安装版 `ndnsf-di cluster check`
  后 `cluster up` 启动实际 MiniNDN。用同一 native 入口完成 FULL、PP2 cut20、EP2 的两轮请求，
  各轮有多 token prefill 和至少两次 decode。校验逐步 token/logits、GDN/QSA/PLE 状态、FULL 的全历史
  重放、模型 Repo 零读写和自然退出。已存在的四层 profile 或 Python 逐层求和只能定位问题。

### T01 · 冻结物料和 CPU FULL

- [ ] 用本机 ORT 1.26.0 的 CPU runner 检查 BF16 外置权重、按需 FP32 展开、PLE gather/EOS、四流
  residual、Gated DeltaNet、QSA 和两份 MoE 部分量；PP 切点载荷必须含 `ple_input_ids`
  与 `position_ids[4,T]`。
- [ ] 已完成的 native 契约：`ExternalBf16RowsRequireCastBeforeCpuMatMul`（BF16
  external Gather/Cast 可用，BF16 MatMul 无 CPU kernel）和
  `Qwen4PleNgramIdsMatchFrozenLayerOneFacts`（PLE/HC/MoE/GDN/QSA/mRoPE 组件样例）。
  完整 CPU 小图、真实权重、ONNX entry 和峰值仍待验证；详见
  [T01 探针](evidence/t01-ort-bf16-probe.md)。
- [ ] 核对本机只读源缓存的 33 个 shard 和官方固定摘要。源文件若尚未准备，记录到 T01 的资产状态，
  T00 的本机实现和验证继续。正式制备和运行从本机缓存开始。
  按 T00 的同一角色和状态契约制备 ONNX 外置物料，验证文件上限、按需 BF16 供数和真实 session
  初始化。在 200 GB 预算内，以安装版单 Provider 跑两轮和全历史重放。历史 Tiger PyTorch 前向仅为参考。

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

- [ ] 沿 T00 的实现从 35B 源工件生成和校验 40 层的 rank-local BF16 物料。记录两个 rank 的执行专家
  ID、局部命中数、实际加载/复制字节、逐层部分量及 SUM。检查 shared 与残差加一次、峰值和清理。
- [ ] 本机 MiniNDN 按冻结的两轮前缀和同一总线程预算跑真实 EP2，与 T01／T02 同口径比较。
  在相同安装候选回归 Qwen3 dense 的 PP／TP 及 Wan。按整组内存预算验收，记录耗时、NVMe、wait 和
  网络字节。分开保存正确性和正式计时，检查正常退出及无缓存越界。
- 设计绑定见 [EP2](contracts/execution.md#ep2)、[EP2 rank 契约](contracts/ep2-qwen4-toy.md)和 [验收](spec.md#验收)。跨角色 SUM 与 request
  状态的统计和检查均绑定原生生产路径。

## 本轮审查记录

初始审查基线为 `Experimental@57bb4f1f`。只读核对官方索引及冻结修订的 33 个 HTTP Range 文件头，
匹配 1,466 个原始张量。索引 SHA-256 为
`0e83dee470bca51ebfd44394ac57cd7136e3ce497660af7c47c171348242e947`。
用 `free -b`、`df -h .`、`lscpu` 和安装头文件复核预算输入。

DSH 会话 `session-047f8afc-adba-4d87-a7a2-42f0ebc74fb7` 的同一目标记录了 18 次
`block`、17 次 `resume`。最后一次为 seq 42073、revision 36、217/256 轮，原因码
`model-reported`。旧报告反复将计划内代码、草案配置和下游任务前置条件列为目标阻塞。
续跑从 T00 当前动作开始，以上输入均可在本地处理。

复查 `spec275@0f3fb544`，BF16 已有 rank-local 算子，QSA mask 生成与 attention 消费已有各自的
组件记录。仍须接进生产层图、状态和真实 NDN 规约。`/usr/local/bin/ndnsf-di cluster check --config tests/fixtures/spec275/local-profile-full-minindn.json`
实测进入配置校验，返回 `DEPLOYMENT_CONFIG_INVALID` 和 `assetRecipe` 等未知字段。该文件是草案，
需由现有宿主生成器产生正式配置。同机 MiniNDN/Mininet 导入成功，仓库构建区存在 Qwen4 custom-op
库，已安装 Provider 仍待同一候选的库及 SHA 绑定验证。此次只验证到这些边界。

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
本地活动入口为 275。原生用例和本机 MiniNDN 走仓库现有工具链。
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


### 2026-12-04 EP2 local BF16

新增 MoeExpertPartialBf16Local，按 rank 本地专家供数；native partial 和 full 一致。


### 2026-12-04 QSA prefill mask

新增 QsaSelectRopeMask；T=4 一致，T=16 有 32 个 mask 差异，未通过。


### 2026-12-04 QSA mask T=16

QsaSelectRopeMask 与 PyTorch mask 0 mismatch（修正测试 key_norm 权重后）。


### 2026-12-04 attention mask

Attention [T,T] mask 与 PyTorch 对比 5.59e-9；QSA mask 尚未自动接入 layer 图。


### 2026-12-04 一层 EP2 rank catalog

两个 rank 的 1 层 stateful catalog 均加载；待合并两 rank、SUM 与 MiniNDN。


### 2026-12-04 合并 EP2 层

一层图含两个 rank 分支 + MoeSum，catalog 加载通过；数值运行受本地 ORT ABI 限制。


### 2026-12-04 EP2 错 rank

rank-input 图运行：合法 {0,1} OK；重复 {0,0} 被 MoeSum identity 拒绝。


### 2026-12-04 EP2 SUM 负例

合法 OK；重复 rank、错 epoch、非 {0,1} rank 均在 MoeSum 被拒绝。


### 2026-12-04 40 层 EP2 复核

final partial_norm=5.546e-9 非零；state 两行一致；此前与最后一层 partial 比较是错误检查。


### 2026-12-04 40 层 EP2 catalog

40 层图加载通过；final partial 非零、state 两行一致；待逐步参考和 MiniNDN。
