# Spec 275 · 任务

## Execution Progress

| 任务／详情 | 状态 | 依赖 | 证据与剩余验收 | Updated |
| --- | --- | --- | --- | --- |
| [T00 · Toy 合同与两轮会话](#t00--toy-合同与两轮会话) | DONE | — | 40 层 FULL、PP2 cut20、EP2 两轮和逐 epoch 张量对照通过。原生宽测 729 项、定向故障测试 8 项和宿主部署 1,047 项通过。 | 2026-12-04 |
| [T01 · 冻结物料和 CPU FULL](#t01--冻结物料和-cpu-full) | IN_PROGRESS | T00 | 第四次正式 FULL 已用同卷直读校验完整权重范围，约 0.36 MB 物料仍走临时文件。正在装配角色 sidecar。 | 2026-12-05 00:18 -06:00 |
| [T02 · PP 与会话](#t02--pp-与会话) | IN_PROGRESS | T01 | cut20 通过实尺结构和缩尺两轮 MiniNDN，会话提交故障边界已复查。等待真实 FULL 基线及同权重 PP2 验收。 | 2026-12-04 21:05 -06:00 |
| [T03 · EP 与全量对照](#t03--ep-与全量对照) | IN_PROGRESS | T02 | 缩小权重已通过两轮逐层对照、top-8 回放和三种布局的实际装配文件对账。真实权重待验收。 | 2026-12-04 17:21 -06:00 |

### T00 · Toy 合同与两轮会话

- [x] 验证现有一层／40 层单进程 EP2 夹具。新增原生逐层独立数值参考，覆盖两 rank 命中、
  有效零贡献、两步 state 传递和 rank 交换错误。详见[运行记录](evidence/t01-ort-bf16-probe.md)。
- [x] 由 `NativeRequestCatalog::load` 封存一层双 rank 的 V2 计划，用原生 C++ 夹具验证
  `[0,128)`／`[128,256)`、双向 SUM、每 rank 的独立状态端口和 material/entry 闭包。
  `Spec182NativePlanning/RequestCatalogBindsQwen4ExpertRanksToSourceAndLocalState` 通过 31 个断言，
  含错专家范围、串 rank 状态、错依赖类型／发送角色和交换同形状态。规划夹具状态是最小累计张量。
- [x] `generate-qwen4-gdn-ep2.py --deployment` 制备一层实际生成图、原生 catalog 和本机 profile。
  本机 C++ ORT 对照两步 prefill／append 与整段重放。保留每个 rank 的 GDN conv/recurrent，
  并以从零重跑的 FULL 图冻结两轮逐 token 贪婪输出。
- [x] 安装版 Qwen4 custom-op 库通过 QSA 组合算子对照。投影接收每个新增 token 的部分 RoPE，
  原始 key 接到旧前缀后生成因果 mask，Attention 使用同一位置切片。两个新 token 的 mask、
  新旧 KV、原始 key 和输出均与独立手算一致。完整 Toy 图仍须绑定各层的状态端口。
- [x] 安装版 `ndnsf-di cluster check` 和本机 MiniNDN 用一层 GDN 验证实际 ACK/Selection、
  两向部分量、两轮 token、前缀接续和非强制退出。第二轮两 rank 均命中会话状态，旧前缀重算为零。
- [x] 一层 QSA EP2 以实际 raw-key 长度恢复连续文本位置，绑定两个 rank 的 KV／raw key。
  本机 ORT 逐步状态与整段重放一致，安装版 MiniNDN 的六个 token、角色接续及清理符合验收。
- [x] 含 PLE 的 GDN 层验证动态 prefill、卷积状态和最近两个 token。C++ 规划从源算子封存
  初始 EOS 值，Provider 把当前角色的值传给各自的 ONNX entry。两轮 MiniNDN token 与独立重放一致。
- [x] 将 GDN、QSA 和 PLE 接入同一条 40 层 EP2 图及角色计划。本机生成 source-cache、catalog、
  tokenizer、generation options 和测试证书，经维护的 renderer 生成 `ndnsf-di-deployment-v1`。
  安装版 `cluster check`、`cluster up` 通过，覆盖双 rank Data、SUM、两轮 token、状态接续和自然退出。
  [运行记录](evidence/t01-ort-bf16-probe.md#四层和-40-层的跨层入口)
- [x] 复核 EP2 准入、错库、重复／错误／缺 rank、错层和 epoch／lineage 比对。原生通用
  worker 的实际准入用例拒绝缺失或错误的 lineage、缺失及重复的贡献和超时后到达的数据，
  并检查失败和取消后的清理与无后继执行。错库由安装部署入口拒绝，错层由 Qwen4 catalog 拒绝。
  [专家契约](contracts/ep2-qwen4-toy.md) · [状态端口](contracts/execution.md#onnx-子图物料与状态端口)
- [x] FULL 和 PP2 复用 Qwen4 V2 源图角色准备、custom-op 和本地状态绑定。安装版 MiniNDN
  三种布局均完成两轮，每轮一次双 token prefill、两次 decode 和末尾状态提交。由 FULL 全历史
  重放核对六个 token、八个 epoch 的 logits、GDN/QSA/PLE 状态及 PP2 切点，另分两次核对
  EP2 的 80 份每 epoch 专家部分量和 80 份每 epoch SUM。所有模型输入来自本机缓存，全部受管进程自然退出。

### T01 · 冻结物料和 CPU FULL

- [x] 本机物料回执可处理全尺寸分块需要的记录数量。110,000 条原生回执通过，旧远端
  上限和本机新上限的超界用例均被拒绝。安装版本机两轮复查通过。[实尺边界记录](evidence/t01-ort-bf16-probe.md#t01-实尺边界验证)
- [x] 用原生 ORT 对照单输出 `HcMix` 和实尺外置 BF16 词表的分块投影。安装版
  MiniNDN Toy FULL 经角色装配执行两轮，744 个 logits／状态张量通过全历史重放比对。
  [输出头验证](evidence/t01-ort-bf16-probe.md#t01-输出头验证)
- [x] 将已锁定的本机 safetensors 按原 dtype 流式封装成 ONNX 外置权重与 initializer 表。
  安装版制备覆盖 128 片 PLE 拼接和 4 GiB 以上源偏移，输出由 C++ ORT 复读。
  [权重制备契约](contracts/execution.md#onnx-子图物料与状态端口) ·
  [验证记录](evidence/t01-ort-bf16-probe.md#t01-本机权重制备)
- [x] 用正式 FULL 编译器生成 40 层图、92 组状态及 BF16 专家视图。实尺合成物料检查
  外置范围，缩小权重走安装版 MiniNDN 两轮，修复 PLE 对 EOS 当前 token 与下一 token 的
  分段时机。[验证记录](evidence/t01-ort-bf16-probe.md#t01-full-图编译与装配)
- [x] 安装版 `ndnsf-di-qwen4-catalog` 封存 FULL V2 目录并交由本机部署生成器，验证
  外置权重超过 4 GiB 的范围、资产清单绑定、端口和状态拒绝边界及实际两轮会话。
  [验证记录](evidence/t01-ort-bf16-probe.md#t01-full-目录封存)
- [x] 固定官方索引、全部分片摘要和部署元数据。按真实文件头验证 FULL 图的外置权重结构，
  用官方 tokenizer 和缩小权重验证 `--source` 产物与安装版原生目录入口的交接。
  [验证记录](evidence/t01-ort-bf16-probe.md#t01-官方快照与资产封存)
- [x] 按封存目录生成正式两轮输入的本机 profile。用同一生成入口在缩小权重上验证安装版
  部署、拒绝错 tokenizer／超词表 token 和 744 个两轮状态／logits 张量。
- [x] 扩展原生两轮回放以支持冻结正式输入和文件式 ORT 加载，缩小权重经相同入口比较
  两轮 logits 与全部状态，并验证实际运行使用的内存限额机制。
- [ ] 用本机 ORT 1.26.0 的 CPU runner 检查 BF16 外置权重、按需 FP32 展开、PLE gather/EOS、四流
  residual、Gated DeltaNet、QSA 和两份 MoE 部分量；PP 切点载荷必须含 `ple_input_ids`
  与 `position_ids[4,T]`。
- [x] 原生组件契约 `ExternalBf16RowsRequireCastBeforeCpuMatMul`（BF16
  external Gather/Cast 可用，BF16 MatMul 无 CPU kernel）和
  `Qwen4PleNgramIdsMatchFrozenLayerOneFacts`（PLE/HC/MoE/GDN/QSA/mRoPE 组件样例）。
  真实权重、完整模型 ONNX entry 和峰值仍待验证；详见
  [T01 探针](evidence/t01-ort-bf16-probe.md)。
- [x] 核对本机只读源缓存的 33 个 shard 和官方固定摘要。全部长度和 SHA-256 校验通过。
  [源缓存与制备记录](evidence/t01-ort-bf16-probe.md#t01-正式权重制备)
- [x] 正式 BF16 文本权重和 FULL ONNX 图已由本机制备入口封装，图包含 40 层和 92 组状态，复用已封存
  权重文件。两阶段均在 200 GB 预算内退出。[资源与摘要](evidence/t01-ort-bf16-probe.md#t01-正式权重制备)
- [x] 安装版原生目录入口用正式资产验证物料、tokenizer、FULL 角色闭包和 92 个状态输入。
  [原生准入收据](evidence/t01-ort-bf16-probe.md#t01-正式权重制备)
- [ ] 完成正式本机配置、按需 BF16 供数和真实 session 初始化。在 200 GB 预算内，以安装版单
  Provider 跑两轮和全历史重放。
  历史 Tiger PyTorch 前向仅为参考。

### T02 · PP 与会话

- [x] 复用正式编译器和原生封存器生成 PP2 cut20。按实尺权重范围检查结构，用缩小权重在安装版
  MiniNDN 两轮校验三种切点数据和各段状态。[验证记录](evidence/t01-ort-bf16-probe.md#t02-正式编译器的-pp2-预验收)
- [ ] 从 T01 冻结的同一套权重和索引生成 cut20 两段只读 closure，保持 QSA/recurrent/PLE state 在各自的层。
  使用新进程复核、实际 Selection、受保护激活与终端反馈。让已安装的 MiniNDN 两 Provider 运行
  完整文本模型。
- [ ] 用跨请求的 append 对照证明第二轮使用已提交状态，验证重复接受、少一段状态、晚到包及提交前
  取消，要求无新后继提交和全部进程清理。验证每轮 logits/token、切点 tensor、Producer 名字、
  模型 Repo 零读写和整组 CPU／内存峰值／读字节。
- 设计绑定见 [FULL 与 PP2](contracts/execution.md#full-与-pp2)。验收使用 C++ 检查和
  `tests/minindn/` 中新增的宿主编排，复用现有 installed cluster 入口。

### T03 · EP 与全量对照

- [x] 从正式编译器的同一 BF16 张量表构造 EP2 本地专家视图，复用原生路由、SUM 和状态准入。
  安装版缩小权重完成两种采集，按文件式 FULL 回放比较每步部分量和规约。
  [验证记录](evidence/t01-ort-bf16-probe.md#t03-正式编译器的-ep2-预验收)
- [x] 安装版 BF16 专家算子在诊断模式下记录每步全局 top-k 和每个实际完成的本地专家。缩小权重的两轮
  检查覆盖 40 层、8 个 epoch，核对 FULL 全历史回放的新增 token 后缀，拒绝错 rank 或偏离 FULL 的选择。
- [ ] 沿 T00 的实现从 35B 源工件生成和校验 40 层的 rank-local BF16 物料。记录两个 rank 的执行专家
  ID、局部命中数、实际加载/复制字节、逐层部分量及 SUM。检查 shared 与残差加一次、峰值和清理。
- [ ] 本机 MiniNDN 按冻结的两轮前缀和同一总线程预算跑真实 EP2，与 T01／T02 同口径比较。
  在相同安装候选回归 Qwen3 dense 的 PP／TP 及 Wan。按整组内存预算验收，记录耗时、实际块设备读量、
  wait 和网络字节。分开保存正确性和正式计时，检查正常退出及无缓存越界。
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
续跑完成了 T00 的三布局正向验收。T01 的全尺寸模型权重仍需出现在本机源缓存中。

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

早期 40 层 catalog 通过结构检查。含 GDN、QSA、PLE 的后续候选见[两轮实测](evidence/t01-ort-bf16-probe.md#四层和-40-层的跨层入口)。
