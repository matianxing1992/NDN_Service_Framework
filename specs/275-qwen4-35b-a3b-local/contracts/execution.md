# Qwen4 ONNX CPU 分布式执行契约

## 冻结模型与张量事实

官方文本配置声明 40 层、hidden 2048、4 路 gated residual、16 个 Q head、2 个 KV head、
256 个 routed experts、top-8、routed 与 shared 中间宽度均 512、词表 248320，
`layer_types` 为 30 个 `linear_attention`（Gated DeltaNet）和 10 个 `full_attention`（QSA），
`full_attention_interval=4`。PLE 配置 `ple_layer_ids=[2]` 按 1 起算，即零基第 1 层；
`ngram_size=3`、`heads_per_ngram=8`，故每 token 取 16 个 ngram 行，序列起始不足两个前缀时
按模型 EOS/掩码规则处理。PLE 的 dilation 为 3、短卷积历史长度 9，四路 hyper-connection 的
input/post/inject 权重都属于 Qwen4 算子。QSA 的 indexer 使用 4 个 index head、1 个 KV head、
head_dim 128、`indexer_budget=2048`、`compress_ratio=4`；路由使用 softmax 后的 top-8，
再在选中集合上归一化；共享专家有自己的 sigmoid gate。Qwen4 的 PLE、路由及 gated residual
以该模型的定义为准。

源权重以 BF16 保存在 ONNX 外置文件。官方专家张量 `gate_up_proj` 为 `[256,1024,2048]`，
`down_proj` 为 `[256,2048,512]`。gate 和 up 依次占合并轴前后各 512 行。
给定 rank 的专家范围 `[e0,e1)`，制备相应专家的 gate_up 行和 down 行，保持专家轴和排序。
运行时按路由只计算本 rank 拥有的专家；未拥有的 top-k 专家贡献为零。
PLE 按哈希读取需要的行，再在受限工作区转为 FP32。FULL、PP 和 EP 都使用这套精度。
权重规模和峰值口径见[主机内存预算](../plan.md#主机内存预算)。

源语义与索引依据。[官方配置](https://huggingface.co/Qwen/Qwen4-35B-A3B/blob/849378c8db0d4537b7c6731738147378729d8920/config.json) ·
[Transformers 参考实现](https://github.com/huggingface/transformers/blob/e5f7ee364564d7ab48ae13507bbbb7bd4326fbda/src/transformers/models/qwen4_moe/modeling_qwen4_moe.py)

## Qwen4-toy 形状

Toy 保留真实模型的算子结构和状态语义，只缩小参数：

| 参数 | Toy 值 |
| --- | ---: |
| layers | **40**，保持 35B 的 layer_types 序列：10 full + 30 linear，full 在 3,7,…,39 |
| hidden | 64 |
| hc_count | 4 |
| PLE layer | 1（0-based） |
| ngram_size / heads_per_ngram / head_dim | 3 / 8 / 8 |
| PLE table | 1,024 rows × 8（单 shard 测试；另用布局单测覆盖 128 shard） |
| MoE experts / topK / intermediate / shared | 256 / 8 / 16 / 16 |
| GDN key/value heads, key/value dim | 4 / 8, 4 / 4 |
| QSA heads/KV/index dim/block/budget | 8 / 1 / 8 / 4 / 16 |
| PP cut / EP experts | 20 / 256→128+128 |
| vocab | 256 |

Toy 的 FULL 捕获必须是 PP2 和 EP2 的唯一参考；MC（merge/commit）和两轮 lineage
与 35B 相同。Toy 的 custom op domain、entry 名称、状态字段和错误码与 35B 完全
一致，只改变 shape/config。Toy 通过的标准是独立计算式或 tiny PyTorch 小张量
逐步一致、FULL/PP2/EP2 的 token/logits/状态一致、两轮重放一致和自然退出。

## 当前调用链与改动

面向 `CPUExecutionProvider`，沿用现有 ONNX 后端注册。现有符号来自 `57bb4f1f`。

| 入口与责任 | Qwen4 接入与待验证点 |
| --- | --- |
| `DI_NativeRequester` → `User::prepareWithSpec` → `ModelPreparationCache` → `NativeRequestCatalog::load` | 复用 `ONNX_SOURCE` catalog 和声明式 cuts/steps。离线制备冻结的一组外置权重及 FULL、PP、EP 图入口。用实际子图声明 PLE、QSA、recurrent state 及两份 MoE 部分量端口。现有 dense Qwen 模板的层与状态假设无法描述这些端口。 |
| `NativeRequestPreparation` → `NativeRequestPlanner` → `NativeV3Placement` → `NativePlanProjectionBuilder` | 根据计划和 ACK 绑定已获授权的 CPU 角色，沿用张量布局、端口、rank、步骤、依赖和物料身份检查。PP 投影一条带多个张量的依赖。EP 投影带 rank 和 op index 的 `TENSOR_PARTIAL`，各 rank 绑定自己的权重范围。 |
| `Provider.cpp` → `prepareMaintainedNativeRole` → `prepareNativeCanonicalOnnxRole` → `OnnxRuntimeModelRunner` | 在实际角色准备阶段核对图入口和本地外置物料。用已安装 CPU SDK 通过同一 runner 执行四类子图。记录角色物料、实际装载字节和会话初始化峰值。 |
| `NativeProviderHandler` → `runNativeEpochCoordinator` → `ProviderRoleWorker` → `Conversation` | 复用 PP Data、EP `CALL_SUBGRAPH` 和 `SUM`、终端 rank 的 token feedback、受保护依赖与有界预取。核对已有 ONNX runner 的会话句柄能承载本模型的全部状态，使用同一 FULL Provider 的新会话全历史重放检查 append。 |

## 类与数据所有权

| 类或符号 | 改动、调用和失效边界 |
| --- | --- |
| `NativeRequestCatalog::load`／`NativeOnnxRecipeAssembler` | 供数单位为已封存的角色、图入口和外置物料范围。制备时建立张量 dtype、shape、文件区间和内容摘要，EP 只写本 rank 的专家通道。保留现有名称、文件范围检查和角色身份绑定。物料损坏、越界或身份不符时，在建 session 前拒绝。 |
| `OnnxRuntimeModelRunner`／`makeSessionOptions` | 用现有 runner 生命周期执行声明的 entry。以小图检验当前 ORT 的 initializer 装载、常量折叠和 CPU 预打包。供数先选行／专家再转 FP32，避免把全表 Cast 折叠为大 initializer。若标准图无法满足 CPU 算子语义或工作集，才在同一 runner 上注册最小 C++ CPU 自定义算子。准备失败释放文件与 session lease。 |
| `OnnxRuntimeModelRunner::stateHandleSnapshot`、`promoteSessionStateToConversation`、`restoreConversationState`、`releaseConversationState` | 现有 ONNX 状态保存在 runner，句柄记录角色和 Provider 身份。映射 Qwen4 的所有状态端口，检查每个 entry 产出的状态都进入当轮集合。提交前验证完整并可恢复。证实现有 stateful I/O 无法覆盖某种状态时，在此 owner 内补齐。 |
| Qwen4 专属状态 | 每 Provider 保存本角色的 Gated DeltaNet recurrent 与 QKV 卷积、QSA KV 和 indexer 的池化/未完成块、PLE 卷积与最近 token 历史。键绑定模型/布局/Provider boot/会话/角色/rank/请求尝试/epoch/前缀谱系。生成 state handle 复用既有类型，状态字节不随 token feedback 传播。重复提交、错 boot 或晚到 Data 失败。 |
| `ProviderRoleWorker`／`NativeEpochCoordinator` | 复用调度、SUM、预取和 token feedback，不加入模型算子。复审 step 完成与 epoch state 提交边界；当已有 hook 能表达释放与完成时沿用。EP shard 进入后临时状态只在本 rank 本轮全部 steps 成功且 guard 有效后可用于 successor；会话接续仅接受已完成请求的全部角色句柄。任何一角失败整轮不可提升到 conversation。 |
| 原生比较器和部署验证 | C++ 比较器逐个 epoch 绑定单 Provider FULL 捕获、角色／rank、shape／dtype、已确认 plan 和最终 token，再检查各层观测。用独立计算式生成局部夹具的期望值。C++ 负例测试负责具体拒绝和无副作用。Python 只准备 fixture、部署配置或启动原生程序。 |

## 三种布局的具体手推

### FULL 与 PP2

1. 取冻结 token 向量 `[t0,t1,t2,...]`，第 0 次请求的 prefill 使用绝对位置 `0..T-1`。两个 Provider
   的 ACK 通过 grant 后，在 `Selection` 确认 `Stage0=[0,20)`、`Stage1=[20,40)`。只打开匹配 closure。
   FULL 使用同一 adapter 把两个层段放入一个 `[0,40)` 角色作为基线。
2. Stage0 做 embedding，再执行第 0 至 19 层。第 1 层（0-based）用本地已验证 PLE 块算 hash、行和
   卷积。各层完成 gated residual 后以 FP32 统一封装 `hcut[T,4,2048]`、`input_ids[T]`、
  `ple_input_ids[T]` 和 M-RoPE 位置 `position_ids[4,T]`（int64，首行为文本位置；进入下层
  rotary 时按上游切为 3 行），按一个计划的 PIPELINE edge 发布。该端点的候选布局须核实没有交叉层
  recurrent/QSA 依赖，张量排列按上游实际四流顺序冻结。Stage1 的 QSA 需要完整位置历史，
  不能只传当前位置。
3. Stage1 核对生产者、请求、epoch、tensor schema 和连续位置，运行第 20 至 39 层、最终 gated mixer
   和词表头。Coordinator 返回 prefill logits 和第一个 token，同时用受认证 feedback 驱动 Stage0
   下一 epoch。prefill 后两轮各只推进一枚新 token，同样经过切点。
4. 下一用户轮对话延续同一物料和 Provider。以已签名谱系关联各角色的 opaque handle，从各自已提交
   前缀状态执行新后缀。同一 FULL Provider 以新会话重放全历史并逐步对比。记录上一轮
   最后发出的 token 是否已进入实际状态，使用现有 append 合同补齐未消费的尾 token；缺记录或状态
   不一致时 typed fail，不跳过词元。
5. 物料或授权失败停在角色准入。延迟／超时和客户端取消后，接收者不推进 epoch，未提交状态释放，
   coordinator 停止发布后继，关闭会话后关闭 owner。每 token 的 PP 活化 payload 至少为
   `hcut 4×2048×4 + input_ids 4 + ple_input_ids 4 + M-RoPE 4×8 = 32,808 B`，
   另计保护、分段、位置历史和反馈开销；T 为大小时按 T 倍增。

### EP2

1. 两 rank 都收到同一已准入文本和位置，持有同一组 256 routed experts 的不同专家范围：rank0 拥有
   `[0,128)`，rank1 拥有 `[128,256)`。两 rank 按相同数学顺序各自生成四流 residual，执行复制的
   attention/PLE/router，并独立产生相同的 FFN 输入、全局 top-8 和归一化权重。PLE 由同一套只读
   权重提供、各 rank 的局部状态独立。每 rank 只计算本 rank 拥有的专家；未拥有的 top-k 专家贡献
   为零。每层候选在 sealed 表中声明 CALL `MOE_EXPERT_PARTIAL`、SUM 和 CALL `APPLY`。
2. rank0 对 experts `[0,128)`、rank1 对 `[128,256)` 计算对应 expert FFN 的 FP32 输出贡献，
   按同一路由权重归约成 `[T,2048]`。两端先算并发布自己的部分量，再进入本地 SUM。这是第一个
   能推动双方的动作；双方都未持有对端贡献的计算 worker。worker 可挂起等 Data 并复用有界预取。
   每个 SUM 按 rank 0、1 顺序消费，检查 shape/dtype、edge、作用域、lineage、rank 和发送者。
3. 两 rank 各自用已规约结果计算 shared contribution、sigmoid gate 及 gated residual，确保在每个
   逻辑输出中仅加入一次。共享专家和非专家并行模块复制执行，这是首版内存/时间代价。下一层从已
   提交的本地母张量消费。40 层各有一个逻辑 SUM，两个 rank 各执行一份。只由 egress rank0 计算
   词表头并采样，已认证 token feedback 扇出到两个 rank。不得把 rank1 当成第二采样者。
4. 每个 epoch 的理论部分量 payload 为 `40×2×T×2048×4`，decode 中 T=1 为 655,360 B，保护、
   分段与重试另计。检查两个 rank 的正向及反向实际发布/入站字节与具体 40 层的身份。已验证相同
   rank/shard 不得重复计入 SUM，缺贡献停在该 op，失败后不提交该 rank 的当前步态到会话。
5. 先用两个可精确表示的小矩阵测试专家范围切分与残差，再使用同源 BF16 权重与 FP32 累加对比 FULL
   和 shard。C++ 对照逐 rank 校验部分量，发现端到端 top-k 或逐步 logits 改变时记录首不一致
   layer/epoch、归约策略与误差来源。采用冻结的数值界和近并列 prompt 检查，不以精确算术替代实测。

## ONNX 子图、物料与状态端口

Qwen4 不能可靠地直接导出为一个带 Python 循环的 ONNX 图。最小实现按下面的 **entry 边界** 切分，
所有 entry 仍由现有 `NativeOnnxRecipeAssembler` 生成角色闭包，并由 `OnnxRuntimeModelRunner`
执行；`CALL_SUBGRAPH` 只负责调用，不引入第二个调度器。

| entry | 输入 | 输出 / 状态 | 复用或新增 |
| --- | --- | --- | --- |
| `qwen4_embed` | `input_ids[T]`、`position_ids[4,T]` | `hcut[T,4,2048]` | 复用 embedding + 四流 repeat。 |
| `qwen4_layer_linear_<n>` | 该层 `hcut`、PLE 输入、conv/recurrent 状态 | 下一层 `hcut`、更新后的 conv/recurrent 状态 | 标准算子优先；Gated DeltaNet 的 chunk/recurrent 扫描若无法由标准图表达，注册最小 CPU 自定义算子 `ndnsf.qwen4::GatedDelta`。 |
| `qwen4_layer_full_<n>` | 该层 `hcut`、`position_ids`、QSA KV/indexer 状态 | 下一层 `hcut`、更新后的 QSA KV/indexer 状态 | QSA 的 block pooling/top-k 是逐 query 循环；不能展开为巨大的静态图，使用 `ndnsf.qwen4::QsaIndexer` 与标准 attention 组合。 |
| `qwen4_ple_1` | `ple_input_ids`、PLE 卷积状态 | PLE 输出 `[T,4,2048]`、更新后的卷积/最近 token 状态 | ngram 哈希、128 个 shard 的 gather 和 dilation conv；不得把 40.96 GB 表整体 Cast 成 FP32。 |
| `qwen4_moe_<n>` | FFN 输入、专家范围 | `TENSOR_PARTIAL[T,2048]` 或完整 MoE 输出 | 复用 `build_moe_ffn` 语义；EP 只输出本 rank 拥有的 128 个专家的贡献。 |
| `qwen4_final` | 最后一层 `hcut` | `last_hidden[T,2048]`、`logits[T,248320]` | 复用 hyper-connection mixer、final norm、lm_head；仅 egress rank0 采样。 |

**物料约束。** 冻结索引有 1466 个张量、33 个 safetensors；现有 assembler 的
`NATIVE_ONNX_MAX_EXTERNAL_FILES=64`，因此 128 个 PLE shard 和 33 个主干 shard 不能各自作为
一个 external file。制备时必须把同一 graph/role 的外置范围合并或按层打包到不超过 64 个外部
文件，同时保留每个张量的 offset/length/digest。角色抽取必须继续使用
`NativeCanonicalByteRangeSource`/范围视图，不得把 initializer 内联进 protobuf 或复制成
第二份内存；否则 111 GB 文本物料无法在 200 GB 预算内完成。BF16 权重在图中以 `Gather`/`Cast` 或自定义
算子的输入边界按需转 FP32；禁止在 graph initializer 上做全模型 Cast，否则 EP2 会超过 200 GB
预算。ORT CPU 不支持某 dtype/op 时，失败必须停在该 entry 的 session 初始化或首算子，不得
静默回退到另一后端。

**状态端口。** 每个 `qwen4_layer_*` 必须显式暴露本层状态，不能依赖 ORT stateful session 隐式
保存：linear 层为 `conv_state[conv_dim,3]` 与 `recurrent_state[32,128,128]`；full 层为
K/V cache、indexer raw-key cache、`indexer_position_ids` 和未完成 block；PLE 为
`ple_conv_state[8192,9]` 与最近 2 个 token。所有状态与模型/布局/Provider boot/会话/角色/rank/
request/attempt/epoch/prefix 谱系绑定；状态的 dtype 和 shape 在角色准入时校验。

## 兼容实现的最小修改集

| 类/符号 | 当前责任 | Qwen4 的最小修改 | 首个拒绝边界 |
| --- | --- | --- | --- |
| `NativeRequestCatalog::load` | 解析声明式 catalog、cuts、steps、rank、物料身份 | 增加 Qwen4 `ONNX_SOURCE` 条目和六个 entry 的角色闭包；声明 `ndnsf.qwen4` custom op domain | catalog/图/物料身份不一致、超出 external file 上界 |
| `NativeOnnxRecipeAssembler` | 抽取角色子图、外置范围和摘要 | 合并/重排 PLE 128 shard 与 33 主干 shard；保留逐张量 offset；生成每 rank 的 EP 通道范围 | 外部文件数、offset/digest、rank 范围错误 |
| `OnnxRuntimeModelRunner` / `makeSessionOptions` | session、initializer、threads、stateful I/O | 注册 Qwen4 C++ CPU 自定义算子；把每层状态暴露为显式 I/O；确保 BF16 cast 只在局部窗口发生。自定义算子库由 Waf/安装生成 `libndnsf-qwen4-custom-ops.so`，通过 `NDNSF_DI_CUSTOM_OPS_LIBRARY` 与 SHA-256 注入，plan 声明 `ndnsf.qwen4` domain；不新增后端 | ORT 无 kernel、session 内存超预算、状态 shape/dtype 不符、库/SHA 不匹配 |
| `NativeCanonicalOnnxAssembler` | 角色投影、cut/rank 绑定 | 为 PP cut20 发布 M-RoPE 位置和两个 token 向量；为 EP 发布 `TENSOR_PARTIAL` 的 40 个 layer 身份 | 缺输入、cut 不连续、rank 权重范围越界 |
| `NativeV3Placement` / `NativePlanProjectionBuilder` | 选择角色、端口、依赖 | 复用 `PIPELINE`、`TENSOR_PARTIAL`、`SUM`；不新增 placement 类型 | 未授权角色、不匹配的依赖/端口 |
| `NativeSourcePartitionStrategy` / `NativeRequestPreparation` | 源目录、层/rank/物料切分 | 仅增加 Qwen4 ONNX_SOURCE 的 profile/role/cut 描述；不改变通用切分策略 | 层范围、rank 覆盖、物料身份不一致 |
| `ProviderRoleWorker` / `NativeProviderSession` / `NativeEpochCoordinator` | 角色执行、跨请求 state handle、step/SUM 调度 | 复用既有 session/handle 和 step 语义；Qwen4 state 端口由 runner 暴露，接入 EP barrier，不把模型状态放进 Provider 全局 | 状态缺失、lineage/boot 不符、重复/迟到 partial、rank 失败 |
| `Conversation` / `NativeProviderSession` | 跨请求会话和状态句柄 | 在两轮请求后 promote/restore 全部角色状态；FULL 重放全历史作为独立 oracle | 状态缺少、lineage/boot 不符、提交前取消 |
| `NativeProviderHandler` | Provider epoch 编排 | 复用现有 handler；只增加 Qwen4 runner 注册和 Qwen4 错误映射 | 错误被当成通用推理失败而丢边界 |

## Toy 必测负例

- 错 ngram 行/越界 PLE shard；
- 缺一个 EP partial、重复 rank、错 rank/edge；
- 缺 GDN conv/recurrent 状态、错 session lineage；
- QSA index 为空块/尾部不足 block；
- PP cut 位置错、缺 `ple_input_ids` 或 M-RoPE 轴；
- Toy 通过后才允许把同一 entry/config 切到 35B 形状。

## 外部实现审计（Strata/Qwen4）

Strata 的 Qwen4 支持是 **GPU/GGUF** 路径：社区 PR 显示 Q8 trunk 约 38.8 GiB、PLE 单独
shard（FP8 约 20.48 GB）、3×32 GB 或 16 GB IQ3 可运行，另有 q4_lite 和 DFlash2；
官方 Qwen4 配置与 Strata 的专家/PLE 分离方式一致。但 Strata 不是 ONNX CPU runner，
不能把它的 GGUF、CUDA kernel、MTP 或 q4_lite 直接放进本地路径；其 3×32 GB 数字也不能
作为本机 14 核 CPU 的容量/时延证明。可借鉴的仅是：**trunk 与 PLE 分开、专家/PLE 按需
gather、conversation cache 和 prompt chunk 的边界**。完整依据：
[Strata QWEN36](https://github.com/Niko1221/Strata/blob/781d7d55abe30e99eb9394a8601f68536cf99f6c/docs/QWEN36.md) ·
[Qwen4 NVFP4/PLE PR #7798](https://github.com/Niko1221/Strata/pull/7798) ·
[Qwen4 3×32 GB 社区基准 #7799](https://github.com/Niko1221/Strata/pull/7799) ·
[Qwen4 16 GB Radeon VII 基准 #7800](https://github.com/Niko1221/Strata/pull/7800)。

## 审计修正记录

- 修正 PP2 切点 payload：Qwen4 使用四行一文本位置的 M-RoPE；旧文本的 `position_ids[T]`
  无法支撑 Stage1 的 QSA/indexer，现改为 `position_ids[4,T]` 并显式携带 `ple_input_ids`。
- 明确 PLE 128 个 ngram shard 与外部文件上限 64 的关系，补充合并/重排制备要求。
- 明确 QSA/Gated DeltaNet 不能整体导出为静态 ONNX 图，增加最小 C++ CPU 自定义算子与显式
  状态端口方案。
- 明确 Strata 是 GPU/GGUF 的外部实现，只作架构/物料参考，不作为 CPU oracle。
- 保留原有验收阈值：FULL/PP2/EP2 的逐步 token、logits、状态和内存/字节对账不放宽。

## 复审边界

复查了 catalog／source-cache 准入、角色投影及 SUM、真实 runner 注册、会话 transfer、C++ fixture
登记及 MiniNDN 入口。现有证据为官方 BF16 索引及全部分片文件头、ORT 头文件和源码调用链。
CPU 小图、完整 ONNX 工件、内存实测、QSA 稀疏执行与 EP 状态接续均待验证。
