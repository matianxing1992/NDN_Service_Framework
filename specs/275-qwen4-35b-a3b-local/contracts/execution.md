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

面向 `CPUExecutionProvider`，沿用现有 ONNX 后端注册。实现复查基线为
`spec275@0f3fb544`。
Qwen4 adapter 从模型事实生成专家归属和图入口；通用 DI 层负责闭包认证、选择、传输、规约和提交。

| 入口与责任 | Qwen4 接入与待验证点 |
| --- | --- |
| `DI_NativeRequester` → `User::prepareWithSpec` → `ModelPreparationCache` → `NativeRequestCatalog::load` | Qwen4 的 `ONNX_SOURCE` V2 路径从封存图核对 CALL、状态和专家范围。FULL／PP2 的两份专家部分量来自同一输入和 router，在同一 CALL 内归约。EP2 的两份部分量由不同角色产生，使用双向 SUM。Wan 的准入仍由其原路径处理。 |
| `NativeRequestPreparation` → `NativeRequestPlanner` → `NativeV3Placement` → `NativePlanProjectionBuilder` | 根据计划和 ACK 绑定已获授权的 CPU 角色，沿用张量布局、端口、rank、步骤、依赖和物料身份检查。PP 为每个跨阶段输入端口绑定一条受保护的依赖。EP 投影带 rank 和 op index 的 `TENSOR_PARTIAL`，各 rank 绑定自己的权重范围。 |
| `Provider.cpp` → `prepareMaintainedNativeRole` → `bindNativeRunnerPreparationContext` → `prepareNativeCanonicalOnnxRole` → `OnnxRuntimeModelRunner` | 角色封存 `ndnsf.qwen4` 时，绑定本机安装库的绝对路径 `NDNSF_DI_CUSTOM_OPS_LIBRARY` 和 `NDNSF_DI_CUSTOM_OPS_LIBRARY_SHA256`。两者进入 `NativeModelRunnerSpec`，校验库字节后由 `makeSessionOptions` 注册；缺摘要、错误格式及内容不符已由原生测试覆盖。显式绑定到 CALL slot 的位置张量由其已准入依赖供给，直接传入 ORT。隐式合成位置的 runner 仍需 adapter 的因果位置策略。 |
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
  rotary 时按上游切为 3 行），按计划中的 PIPELINE 端口发布。该端点的候选布局须核实没有交叉层
   recurrent/QSA 依赖，张量排列按上游实际四流顺序冻结。Stage1 在自己的 QSA state 中保留完整
   位置历史，以本轮新位置继续更新。

   40 层 Toy 的 cut20 发送 `hcut[T,4,64]`、`ple_input_ids[T]` 和 `position_ids[4,T]`。
   Toy 使用连续文本位置和四个同值位置行，从第一层 QSA 的本地历史长度恢复偏移。Stage1 用
   `ple_input_ids` 的序列维检查切点形状并消费文本位置行。全尺寸位置历史、M-RoPE 三轴和独立
   `input_ids` 载荷在 T01／T02 验证。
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
2. 按[专家与部分量契约](ep2-qwen4-toy.md#层内协议)划分本地专家、汇总全局 top-8 的局部贡献。
   每 rank 发布一份 `[T,2048]`，包括没有本地专家命中时的零部分量。两个 rank 各完成一份本地
   SUM，校验 shape/dtype、edge、作用域、lineage、rank 和发送者，等待期间复用现有有界预取。
3. 各 rank 从自己的 FFN 输入计算 shared expert 和 sigmoid gate，在 routed SUM 结果上加一次，
   再应用各自的 HC 残差。下一层消费这份完整本地结果。40 层各有一个逻辑 SUM，两个 rank 各
   执行一份。仅 egress rank0 计算词表头和采样，已认证 token feedback 扇出到两个 rank。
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
| `qwen4_embed` | `input_ids[1,T]` | `ple_input_ids[T]`、`hcut[T,4,2048]` | 从外置 BF16 embedding 取当前 token 行，转换为 FP32，再复制到四路状态。文本位置由当前 token 数及首个 QSA 的已提交 key 长度构造。 |
| `qwen4_layer_linear_<n>` | 该层 `hcut`、PLE 输入、conv/recurrent 状态 | 下一层 `hcut`、更新后的 conv/recurrent 状态 | 标准算子优先；Gated DeltaNet 的 chunk/recurrent 扫描若无法由标准图表达，注册最小 CPU 自定义算子 `ndnsf.qwen4::GatedDelta`。 |
| `qwen4_layer_full_<n>` | 该层 `hcut`、`position_ids`、QSA KV/indexer 状态 | 下一层 `hcut`、更新后的 QSA KV/indexer 状态 | `QsaProject` 按新增 token 投影 query 和原始 key。追加原始 key 后，`QsaSelectRopeMask` 按 `[新 token 数, 总 key 数]` 生成因果选择并交给 `Attention`。从完整位置历史取 key 的 RoPE 行，从新位置取 query 的 RoPE 行。两者都只旋转冻结配置指定的通道前缀。 |
| `qwen4_ple_1` | `ple_input_ids`、PLE 卷积状态 | PLE 输出 `[T,4,2048]`、更新后的卷积/最近 token 状态 | ngram 哈希、128 片拼接表按行 gather、dilation conv。EOS 使用当前段的历史进行哈希，下一 token 从新段开始。 |
| `qwen4_moe_<n>` | FFN 输入、全局 router、已封存的 BF16 专家视图 | `TENSOR_PARTIAL[T,2048]` 或本地完整 MoE 输出 | 复用 `qwen4MoeRoute` 和局部专家核，由输入 shape 得到 T。FULL 在本地消费两个互不重叠的专家范围。EP 只绑定本地 128 个专家及其全局 ID 区间。 |
| `qwen4_final` | 最后一层 `hcut` | `last_hidden[T,2048]`、`logits[T,248320]` | 加载 `hyper_connection_mixer` 的分组 RMSNorm 与两份低秩权重。`HcMix` 使用空注入标记和一个输出，随后调用 `lm_head`；仅 egress rank0 采样。 |

CPU 词表头使用原始行序的 BF16 `lm_head.weight[vocab,hidden]`。在图内按 512 行做
`Loop → Slice → Cast → Gemm(transB=1)`，按词表顺序拼回 `[T,vocab]`。切片索引取自
循环迭代，ORT 可在单次迭代内释放 FP32 权重工作区。直接把整张常量矩阵 Cast 为 FP32
会在部署采用的 ORT BASIC 优化下保留整张转换结果。两条路径的实尺探针见
[T01 输出头验证](../evidence/t01-ort-bf16-probe.md#t01-输出头验证)。

前 40 层的 `HcMix` 保持启用注入，产生 mixed 与 injection 两个输出，后者由 `HcExpand` 消费。
输出头没有 block-inject 权重，也没有单独的 final norm。`HcMix` 在实际 ONNX 输出数量与注入模式不一致时拒绝。

**物料约束。** 冻结索引有 1466 个张量、33 个 safetensors；现有 assembler 的
`NATIVE_ONNX_MAX_EXTERNAL_FILES=64`，因此 128 个 PLE 逻辑 shard 和 33 个源分片不能各自作为
一个 external file。制备时必须把同一 graph/role 的外置范围合并或按层打包到不超过 64 个外部
文件，同时保留每个张量的 offset/length/digest。角色抽取必须继续使用
`NativeCanonicalByteRangeSource`/范围视图，不得把 initializer 内联进 protobuf 或复制成
第二份内存；否则 111 GB 文本物料无法在 200 GB 预算内完成。BF16 权重在图中以 `Gather`/`Cast` 或自定义
算子的输入边界按需转 FP32；禁止在 graph initializer 上做全模型 Cast，否则 EP2 会超过 200 GB
预算。ORT CPU 不支持某 dtype/op 时，失败必须停在该 entry 的 session 初始化或首算子，不得
静默回退到另一后端。

宿主制备入口 `Experiments/prepare-qwen4-onnx-weights.py --source DIR --lock FILE --output DIR`
接受本机 safetensors 目录和独立可信的快照摘要清单。清单用 `revision` 绑定源提交，用
`files` 逐文件绑定 `path`、`bytes` 和 SHA-256，覆盖官方索引及索引列出的全部分片。
`pack_checkpoint` 先校验大小、摘要、索引与 safetensors 区间，再以最多 1 MiB 的读取块写
`model.onnx.data`。它保留全部文本权重的原 dtype，将 PLE 逻辑分片按 0 至 127 的数字
顺序拼成单个二维表，输出 `initializers.pb`（仅含外置 initializer 的 ONNX `GraphProto`）。
图制备器从该表取需要的张量、shape 和 64 位文件偏移，封存实际 graph 后交给
`NativeRequestCatalog::load`。命令返回源清单和两份产物的摘要。权重目录由本次命令独占，
失败时清理本次输出，原快照及既有输出继续可用。摘要清单的权威性来自冻结的官方修订，
安装版加载和推理资格由实际 ONNX graph 与对应角色证明。

正式路径使用安装版 `Experiments/recipes/qwen4-35b-a3b-source.json`。它固定索引、33 个分片、配置、
许可证、上游生成设置及兼容 tokenizer。首次获取的资产进入本机源缓存；模型制备、部署和验收全程使用本机文件。

`Experiments/prepare-qwen4-onnx-graph.py --source DIR --weights DIR --weights-receipt FILE --output DIR`
接收本机源缓存和权重制备回执。它核对回执中的源清单摘要、配置和权重，再封存本机资产清单及配套 recipe。
`--config FILE` 可单独执行图编译。`FullGraph` 核对各权重的 dtype、维度和文件范围，
按 `layer_types`、PLE 层号和 attention 配置生成 FULL 图。每层按专家轴把 gate/up 和 down
分别绑定为两个无重叠的外置视图，保留共用的 BF16 sidecar。它输出 `stack-full.onnx`、
`stack-full.layout.json`，并在同一文件系统链接已制备的 sidecar。布局声明 92 组状态输入及
后继端口，供后续目录封存读取。`NativeOnnxRecipeAssembler` 将 `PleGather` 的权重视为
shape-independent，shape 分析只读取表的维度。正式资产身份仍由原生 source loader 验证。
正式 PLE 表固定为 `[160003584,128]`，短表在图制备时拒绝。PLE 分段使用 `248044`，
正式生成配置从冻结的 `generation_config.json` 绑定停止 token `[248046,248044]`。
正式两轮 profile 直接传入冻结 token ID。用户文本中形似控制标记的字符串按官方聊天编码转成普通 token，
fixture 按官方模板显式记录协议标记的 ID，兼容 tokenizer 用于 C++ 解码。

安装版 `prepare-qwen4-minindn-profile.py --assets DIR --fixture FILE --output DIR --request-timeout-ms N`
从同目录的资产清单、recipe 和已封存目录生成通用本机 profile。它使用已安装的有线拓扑和目录声明的角色、
状态端口及物料字节预算，核对 fixture 的 tokenizer 身份，并限制两轮输入加生成至 256 token。
`--capture` 用于正确性运行。固定输入见 `Experiments/profiles/qwen4-35b-a3b-minindn-turns.json`。
`prepare-native-deployment.py --local-profile-file PROFILE --asset-manifest MANIFEST --offline`
继续负责生成实际部署配置与角色凭据。

`prepare-qwen4-onnx-graph.py --mode pp2` 从同一张量表编译 cut20，两个角色分别拥有 47 和 45 组状态。
第二段从经验证的前段数据取 `layer19.hidden0`、`ple_input_ids` 和 `position_ids`，用本段 QSA 状态
的前缀长度构造历史 RoPE，位置和张量的类型、shape、生产者及接续关系由原生 catalog 封存。
目录按各范围实际使用的 initializer 对角色计费，共用 initializer 在每个使用角色计入，剩余内存由两个角色平分。

`--mode ep2` 复用同一 BF16 sidecar。rank0 负责输入 embedding，并通过现有 `ACTIVATION` 边交付
`hcut` 和 `ple_input_ids`。每个 rank 用自己的 QSA 历史和 PLE 状态恢复本地算子输入，按本 rank
的专家范围取权重。每层每 rank 生成一份部分量并经 `TENSOR_PARTIAL` 交给对端；原生 V2 `SUM`
绑定这两份部分量。两 rank 各有 92 个状态输入，rank0 负责最终词表投影。
`--capture partials` 与 `--capture sums` 分别保留中间张量与状态，使用同一输入独立运行。
正式 profile 在 `providerCapture` 显式给完整采集每张量 4,194,304 个元素、每请求 2 GiB；Provider
目录仍受 4 GiB 总限额。`OnnxKvStateProbe` 将元素预算交给 `OnnxRuntimeModelRunner`，在复制前检查，
并对规约张量与本地文件写入应用同一限制。未提供元素预算的完整采集仍使用既有 131,072 个元素上限。
专家轨迹使用 `cluster up --debug` 和 `NDNSF_DI_DIAGNOSTIC_LOG_FILTER='*=NONE:ndnsf.di.Qwen4Experts=DEBUG'`。
BF16 kernel 在每个专家的贡献累加完成后记录该路由槽位，算子退出时按输出端口写入全局 top-k 与已执行 ID。
非本 rank 的位置保留 `-1`。`tests/minindn/check_qwen4_expert_routing.py` 验证两个 Provider 的逐层、逐 epoch
选择与实际执行范围，并以冻结输入计算每轮新增 token 对应的 FULL 全历史回放后缀，逐槽位核对 top-k。

安装工具 `ndnsf-di-qwen4-catalog ASSET-MANIFEST.json GRAPH-RECEIPT.json REQUESTER-PREFIX`
从与资产 manifest 同目录的 graph、外置权重、layout 和 tokenizer 生成 FULL 目录。
图制备回执承诺 layout 的文件名、字节数和摘要。原生入口用范围读取器验证外置权重，
根据实际图节点及端口建立一个 V2 `CALL_SUBGRAPH`。它验证 40 层覆盖、92 组原名
与 `.next` 对应的状态，以及唯一的非状态输入 `input_ids:int64[1,seq]` 和输出
`logits:float32[seq,vocab]`，再由 `NativeRequestCatalog::load` 验证并封存。
`model_name` 使用 manifest 的 `repository`，部署 profile 的 `model.repository` 使用同一值，
`model.name` 可用本机资产名。部署制备在写入前核对 catalog 与已验资产的 manifest 摘要、
图与权重摘要及字节数和 canonical graph 摘要，随后绑定本次部署的实际 Producer 名称和路径。

目录按图和外置文件长度计算 `max_source_bytes=S`。Provider 把选中物料和解析预留计入同一
`max_assembled_bytes`。Qwen4 目录为清单和收据各采用 64 MiB 发布上限，再调用共享的
`nativeCanonicalMaterialParseReservation` 计算预留。目前 `max_assembled_bytes=A=S+1,536 MiB`。
正式 profile 的 `artifactCacheMaxMiB` 至少覆盖
`ceil((S+A+65536)/2^20)`。Requester 的 `maxPreparedBytes` 至少覆盖
`2S+A`、两份配置及 256 KiB。111 GB 权重下两项分别约为 224 GB 和 335 GB。
这些是缓存准入计数，200 GB 运行内存预算由进程组峰值另行验收。

本机 profile 可通过 `budgets.preparationTimeoutMs` 指定独立的 Requester 源物料准备时限。
`prepare-native-deployment.py` 校验后投影为 `limits.preparation_timeout_ms`。`DI_NativeRequester`
将其用于 `RuntimeConfig::preparationJobTimeout` 和 `User::prepare` 的调用选项，接纳范围为
1 至 3,600,000 ms。旧配置沿用 `bootstrap_ms` 作为准备时限。Runtime 启动与正式请求分别读取各自的预算。
会话请求的原生提交入口对用户给定的请求上限和授权的剩余保留期取较短者，wire 请求期限至少比
会话保留期限早 1 ms。提交时同步确定本机执行期限。若剩余时间已无法覆盖 ACK 窗口，请求在发送前失败。
接续沿用已提交 checkpoint 的保留期限。

`NativeFilesystemArtifactPublisher::publish` 在生成本机物料回执前校验记录总数。
`prepareNativeCanonicalOnnxRole` 通过已选角色的物料名和 Provider 配置选择文件缓存读取器，
核对回执的名称、内容摘要及模型身份后，以 `FILESYSTEM` 调用 `parseNativeCanonicalMaterialReceipt`。
该路径支持至多 131,072 条记录，单对象仍上限 64 MiB，同时保留解析内存预算。远端回执、内联记录
和 owner 恢复沿用 65,536 条记录的上限；回执字段与逐块校验规则相同。

**状态端口。** 每个 `qwen4_layer_*` 显式暴露本层状态。Linear 层为展开的
`conv_state[conv_dim*3]` 和 `recurrent_state[32*128*128]`。QSA 层保存 K/V 和 indexer
raw-key 行，连续文本的历史位置和未完成 block 由已提交的 raw-key 长度确定。PLE 保存展开的
`ple_conv_state[8192*9]` 和最近 2 个 token。所有状态与模型/布局/Provider boot/会话/角色/rank/
request/attempt/epoch/prefix 谱系绑定，dtype 和 shape 在角色准入时校验。

## 兼容实现的最小修改集

| 类/符号 | 当前责任 | Qwen4 的最小修改 | 首个拒绝边界 |
| --- | --- | --- | --- |
| `NativeRequestCatalog::load`／`qwen4::bindQwen4ExpertPlan`／`NativeRequestPreparation` | 解析源图、角色、步骤和状态绑定 | `ONNX_SOURCE`、`adapter=qwen4` 和显式 V2 step/edge 模板进入 Qwen4 EP 准入。核对源图 CALL 边界、每层双向 SUM、局部专家轴和状态归属，再由通用角色准备和 entry 抽取使用封存的图坐标。当前以实际 ONNX 源图验证专家配置字节。 | 重叠/漏专家、错端口、状态或身份 |
| `NativeOnnxRecipeAssembler`／`NativeCanonicalOnnxAssembler` | 生成角色子图和认证材料 | 按 rank 绑定 BF16 专家轴字节区间及每层 initializer。仅保留本地范围的外置数据，PLE 按大文件合并逻辑 shard，逐段维护摘要。 | 外部文件数、offset、digest、非本地专家范围 |
| `MoeExpertPartialBf16LocalKernel`／`qwen4MoeExpertPartialBf16Local` | 从真实 `[T,H]` 读 T，以 ORT 张量视图直接读取命中专家的 BF16 | 保留全局 router 的 256 个输出，逐 token 按全局 ID 过滤后索引本地专家。缩小权重覆盖多 token prefill 和零贡献，正式候选仍需验证三种布局。 | config 长度、越界 ID、形状/范围/预算错 |
| `OnnxRuntimeModelRunner`／`makeSessionOptions` | session、custom op、显式海量 initializer 和状态 I/O | 校验已安装库和摘要，验证 EP 每角色只打开本地专家范围，测量 BF16 载入/预打包与工作区。保持 GDN、QSA 和 PLE 的逐层 I/O。 | ORT 无核、库/SHA 不匹配、状态 shape/dtype、会话预算 |
| `NativeV3Placement`／`NativePlanProjectionBuilder` | 选择角色并绑定计划 | 沿用角色 ACK/Selection。把专家范围的物料承诺与 rank 绑定，投影两份同层 SUM slot，保持现有 `TENSOR_PARTIAL` wire。 | 未授权角色、错 rank 或消费者端口 |
| `ProviderRoleWorker::admitFetchedStepInput`／`sumTensorBundleViews`／`NativeEpochCoordinator` | 验证对端 Data、计算 SUM 并推进 epoch | 用现有 Data/lineage 校验和经过封存的两个 slot，生产验证放在归约前，覆盖本地及远端值。归约后调用本地 APPLY。复用 `sumTensorBundleViews`，数学夹具 helper 不承担协议 admission。 | 重复/错误/迟到部分量、期限、非法输出 shape |
| `Conversation`／`NativeProviderSession` | 跨请求会话和状态句柄 | 每轮成功后提交所有已选角色的本地状态，第二轮复原后执行后缀。失败或取消后释放本轮候选状态。 | 缺状态、错 lineage/boot、取消后到达 |

## Toy 必测负例

- 错 ngram 行/越界 PLE shard；
- EP 计划专家范围有重叠或空洞、错全局到本地索引、缺 partial、重复 rank、错 layer/edge/epoch；
- 正例单独覆盖一个 rank 无本地命中时的有效零部分量，和两 rank 下一层输入包含相同的 shared expert；
- 缺 GDN conv/recurrent 状态、错 session lineage；
- QSA index 的空块、尾部不足 block，以及两条 query 的选择不同且不能看到未来位置；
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

一层 EP 规划夹具已经从 catalog 准入到双 rank 角色、局部物料和有状态 ONNX entry。已有局部专家与
QSA mask 的 ORT 组件结果。完整 Toy 层图的生成和分布式状态、35B ONNX 工件和安装版 MiniNDN
均待验收。历史结果见[现有证据](../evidence/t01-ort-bf16-probe.md)。
