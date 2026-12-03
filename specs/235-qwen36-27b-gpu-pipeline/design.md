# Spec 235 · Tiger 实验输入、测量与验收合同

## D0 · 实验范围与执行位置

本设计服务于[Spec 235 需求](spec.md)。T001—T006 的本机范围仅包括轻量编辑/静态审阅、控制文件交付、
SSH/Slurm查询及小型结果取回；模型下载/导出/归并/完整摘要、构建、focused C++、
实体节点 NFD 连通性验收、算子探针、CPU/GPU 推理和独立 oracle 均在 Tiger compute allocation 执行。
Tiger登录节点不执行重操作。GPU无合格节点或排队时同轮申请CPU，不恢复本机模型或测试。

D1—D4保留冻结模型事实、历史源码定位、兼容性风险与测量合同；历史探针结果不是当前
已交付候选的资格。消费同一封存候选和维护入口，先记录真实可用能力；缺失的导出、
ABI、TP、CUDA取证或oracle能力在旧批次中作为外部产品前置。T007 的新增产品范围见 D5。
获得新候选后在Tiger重验受影响门禁；原完整参考/严格比较失败不能用诊断图成功覆盖。

按[计划P1](plan.md#p1--冻结材料与安装候选)管理远端输入、quota和缓存，
[任务结果索引](tasks.md#tiger-实验结果)为唯一状态记录；`.tmp`、本机模型和旧results只作历史出处。
D1—D4 为历史依据。D5 单独固定并核对最新 Experimental 源码。

## D1 · 模型与两段契约

1. 在Tiger CPU allocation离线准备，从冻结的官方快照和 tokenizer 开始。先查是否已有同 revision、精度、状态 ABI、
   且 SHA256 完整的整图与外部权重，再复用。已有
   [Qwen3.5-family exporter 实现](../../examples/python/NDNSF-DistributedInference/llm_pipeline/llm_pipeline_lib.py)
   的 `write_qwen_onnx_stage_artifacts` 支持给定 `roles`、`stages=2`、`model_revision`、
   `dtype='float16'`、`stateful=True` 和 `allow_download=False`，可生成两段的离线端口参考。
   复用底层 `_export_qwen_onnx_stage` 生成可供 C++ 分段和未切分参考共同消费的整图。
   历史整图导出把每类状态按层堆叠成一个大张量；候选必须已有按实际层粒度声明的
   入出端口，由具体切点归属给两段，同一整图仍能独立运行。一个跨层大状态端口无法由角色映射
   自动拆成两个所有者；不满足时记录ABI缺口并等待外部交付。0.6B/4B 使用现有按层 KV 端口，复用端口归属、状态配对和准入逻辑。
   先用小的同结构图检查空 state 的 prefill、非空 state 的 decode 和跨轮推进；小图验证后再导出 27B。
   可先对照下面的公开 decoder 图验证按层状态合同，减少重复导出。
   [历史 sealer](../../tools/ndnsf-di/export_spec175_qwen36_stateful_onnx.py)
   的 `--model --io-manifest --output --stage --layer-begin --layer-end` 消费已有图，不执行权重导出。
   [历史三段入口](../../NDNSF-DistributedInference/ndnsf_distributed_inference/adapters/qwen/placement.py)
   的 `build_qwen36_27b_three_stage_adapter` 固定三段。可复用离线函数及已有权重源，
   两段的 profile/receipt/manifest 独立生成；容器执行使用 C++。
2. 在源码图上核对每层到节点的映射、合法前沿、embedding 在 S0、最终 norm 与 lm_head 在 S1。
   `node_mapping` 必须完整且无重复覆盖实际顶层 ONNX node ordinal。图内控制/位置节点按其实际
   消费关系分配。对 `NativeCanonicalRolePreparer` 核对跨段 frontier、initializer 真实长度和 GPU offer。
   [NativeRequestCatalog](../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.cpp)
   的原生 QWEN 入口消费 `layer_ranges`、`roles`、`tensor_degrees`、`resources_by_role`、
   首末角色及源图/initializer 摘要；[NativeQwenPlanner](../../NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.cpp)
   已有 degree-one 层切分支。按 [需求表](spec.md#目标与边界) 的各模型等分范围提供实际图节点与端口，核对候选、
   role projection、material assembly 出口的两段摘要。若小图在Tiger复现缺口，保留catalog/分段
   投影失败并作为外部前置，不在本Spec补产品字段或实现。自动 ONNX attention-state 识别曾按 KV 对构造 generation cut，不能据此推定它覆盖
   Qwen3.6 的递归/卷积状态。
3. 每个阶段持有 8 个 full-attention 层的 KV、24 个 linear-attention 层的卷积及递归状态。
   manifest 按实际图记录每对入出端口、dtype、axis、shape、初始化与 successor；可在段内聚合。
   历史 exporter 公开 `position_ids=[4,batch,T]`，而原生 runner 与独立 oracle 都构造 `[1,T]`。
   文本候选优先让导出图公开 `[1,T]`，按经验证的文本 M-RoPE 规则在图内展开为四轴；
   用固定真实模型输入证明与历史四轴输入的 prefill/decode 一致后才冻结，避免两端各自猜测位置。
   将 KV 动态轴 `past_seq/total_seq` 规范成参考 oracle 已识别的 `past_sequence_length/total_sequence_length`
   并验证时序；卷积、递归固定维度逐端口核对。继续按 `positionInputPolicy` 检查位置及掩码。
   使用真实 `head_dim`，递归态如有 FP32 由图决定。S0 默认向 S1 发布 FP16 `hidden_states`
   [1,T,5120]；验证 export/cut 后如有额外依赖，逐一注明名称、类型、字节及来源。状态留在所属
   Provider，stage 间 activation 依赖中出现状态端口即失败。Cold 用新会话空状态，Warm 用同一
   权限 lease 与完整 checkpoint 的下一轮。候选 state 必须完整提交；拒绝后丢弃未提交状态。
4. [OnnxRuntimeModelRunner](../../NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.cpp)
   已消费 `stateSuccessorMap`、`positionInputPolicy` 并比较 ORT 实际端口列表。
   T001在Tiger验证cold assembly与assembled-cache命中接收同一份runner元数据；若端口映射
   被过滤，记录现有C++投影缺口，等待外部候选修复，不在缓存分支临时补默认值。
   测试删一个卷积 successor、错 dtype 或位置轴，均须在 native admission / session 初始化报首错。
   小图使用已有 ONNX 安装探针和生产 runner 测试，验证第一 token、一次 decode、一次 warm append；
   大模型的 CUDA kernel 和容量另做实测。
5. [原生文件 source-cache](../../NDNSF-DistributedInference/cpp/ndnsf-di/native-filesystem-artifacts.cpp)
   对图文件有 64 MiB 上限，initializer 走 range read。冻结单一 external initializer 文件，
   离线按 tensor offset/length 有界归并多文件数据，保留同目录相对 location，校验区间和摘要。
   检查整图/metadata/objects 上限和实际峰值 RSS。27B 准备与装配必须经过支持 range 输入的 production
   recipe assembler；发现native compatibility全文件读分支时保留首边界，转外部前置。

27B 的公开 [ONNX decoder](https://huggingface.co/onnx-community/Qwen3.6-27B-Onnx/blob/b8c7bf580715466a2fdbe6231447698bc86273f1/model.onnx)
已按图 SHA256 `d4de6232ec26f0fa1f8e1059f8c6066dbe5f8bf238b7d83d0aa345e2bcbc9a51` 校验。
它有 48 对按层命名的卷积状态、48 对递归状态和 32 对 K/V 状态。状态和 logits 均为 FP16，
K/V 形状 `[B,4,T,256]`，卷积 `[B,10240,3]`，递归 `[B,48,128,128]`。同时它接收
`inputs_embeds=[B,T,5120]` 和 `position_ids=[3,B,T]`。历史四轴图的变换不能直接套用到该三轴图。
其 904 个外部 initializer 已指向同一 sidecar，图中最大结束偏移 `51318685696` B。
在 `32/21/48/16` 四个切点，每个上一层到下一层的直接前沿都是归一化残差和 MLP 投影两个
FP16 `[B,T,5120]` 张量，batch 1 的两项合计 `20480*T` B，32 tokens 为 `655360` B。
该下界只计原图层与层之间的数据，仍须按实际角色图检查共享 mask、位置节点及其他控制依赖。
按相同端口形状推算，batch 1、128 个已提交 token 时，卷积、递归和 KV 分别占
`2949120`、`75497472`、`8388608` B。合计 `86835200` B 是一份整图状态的原始大小，
部署时按各 stage 的实际层归属核对资源预算和 checkpoint 大小。
参考程序用 `splitter.resources_by_role[].kv_bytes` 的和约束全部状态分配。保留该字段并把三类状态全计入，
否则可能在还未执行首个 token 时触发 `state-budget`。按真实图生成显式 successor，例如
`past_key_values.0.conv_state=present.0.conv_state`，并提供分段后的完整状态端口，以免依赖名称后缀猜测。

该图用于离线合同参考。在下载权重前，先锁定来源与 Spec 指定的官方 checkpoint 的对应关系，核对
token embedding 权重可从同一 revision 取得，并以小图验证可在离线图中把已核验的 embedding 查表和
文本位置展开接到现有 `input_ids`、二维 `position_ids` 入口。未核实权重来源时，使用上面的官方快照导出路径。
固定官方 27B 配置声明 `text_config.tie_word_embeddings=false`，生成入口必须取独立 embedding 权重。
已核验冻结 checkpoint 的索引与首分片头部。输入权重为 `model.language_model.embed_tokens.weight`，
位于 `model-00001-of-00015.safetensors`，类型 BF16，形状 `[248320,5120]`，原始长度 `2542796800` B。
在 FP16 资产准备步骤转换并保留此输入权重的来源摘要和数值验证。尾部 `lm_head.weight` 位于另一分片。
完整分片的 SHA256 为 `5f21d4e349aef6c74bedef7b3835dc8c11a16dd5ce72f4437e2284f1e83736e9`，
目前只核对索引和头部，真正读取时须复验分片与所用权重。 [冻结 checkpoint 索引](https://huggingface.co/Qwen/Qwen3.6-27B/blob/6a9e13bd6fc8f0983b9b99948120bc37f49c13e9/model.safetensors.index.json)
两种输入准备路径都以同一按层状态合同交给原生装配和执行，Requester 与 Provider 不新增模型专属启动器。

公开图的首层 RMSNorm 系数已从冻结 sidecar 实际读出。三个线性注意力张量的样本与官方
checkpoint 转为相应类型后的数值完全一致。RMSNorm 的公开 FP32 系数则精确吻合
BF16 加一再提升为 FP32。Qwen3.6 使用的 Qwen3.5 参考实现先将权重提升为 FP32 再加一。
优先使用保留参考语义的官方快照导出。若复用公开图，须从已验官方权重生成匹配参考算术的
RMSNorm 系数，重验整图和分段结果后封存新摘要。按现有图消费者已定位 161 个非 gated
RMSNorm 记录，共 2674688 B，分别映射到官方分片 08 和 15。实际修正前核对每个记录的完整
来源、shape、算子及旁路消费者。保持 gated RMSNorm 的原系数规则。
[固定 Transformers 参考实现](https://github.com/huggingface/transformers/blob/v5.4.0/src/transformers/models/qwen3_5/modeling_qwen3_5.py#L3449-L3457)

公开 decoder 使用 `com.microsoft` 的 `LinearAttention`、`CausalConvWithState` 和 `MultiHeadAttention`。
先复用 Waf `ort-required-operators` 对实际 ORT 版本运行 `cpu-fp16` 和 `cuda` 检查卷积及递归。
现有小探针用 `channels_last=1` 且不包含 `MultiHeadAttention`，另在同结构 8 层图验证候选的
实际状态形状、激活函数和全注意力，再做 27B 资源申请。未加载权重的图审计只证明结构和端口。
ORT v1.26.0 的 CPU 注册表中这三个算子只有 `float` 注册，不能据此判断优化后的 FP16 图能否执行。
对已通过算子几何校验的图实测 CPU 参考能力，若资源或 CPU 执行能力不足则走 D3。 [固定 ORT CPU 注册表](https://github.com/microsoft/onnxruntime/blob/v1.26.0/onnxruntime/contrib_ops/cpu/cpu_contrib_kernels.cc#L1596)
若可用算子与官方快照路径不同，各自的图、权重、参考和实验收据保持同一材料链。

原生探针已确认公开图的 FP16 卷积和递归可在 ORT 1.26.0 CPU 推进状态。公开图的全注意力把
6144 宽 Q 和 1024 宽 K 交给同一个 `MultiHeadAttention`，CPU 首个 prefill 实际拒绝。
该版本 CUDA 实现调用同一个 `CheckInputs`，源代码同样要求 rank-3 的 Q/K 宽度一致。由此可推断
原样公开图不能作为当前 CUDA 候选，仍保留真机验证。 [共享输入检查](https://github.com/microsoft/onnxruntime/blob/v1.26.0/onnxruntime/contrib_ops/cpu/bert/multihead_attention_helper.h#L1397) · [CUDA 调用](https://github.com/microsoft/onnxruntime/blob/v1.26.0/onnxruntime/contrib_ops/cuda/bert/multihead_attention.cc#L1493)

若继续复用公开图，先以离线图变换接回现有 `GroupQueryAttention` 合同。用真实图确定 query/KV heads
并保留已旋转 Q/K、FP16 additive causal mask、独立的四头 past/present 和原图 `scale=0.0625`。
32/1/32 CPU 探针已验证同形状 GQA 的掩码与状态。正式共享输入必须由原始 mask 和实际 past 容量
生成合法的 `seqlens_k` 与 `total_seqlen`，明确有效 token 及支持的 mask 约束。先在八层同结构图
作逐值 CPU/CUDA 比对，再按同一图和材料冻结正式候选。 [ORT 1.26.0 CPU GQA 参数](https://github.com/microsoft/onnxruntime/blob/v1.26.0/onnxruntime/contrib_ops/cpu/bert/group_query_attention.cc#L743)

公开图的掩码路径还有两个独立缺口。长度读取引用了未声明的第 0 层 KV，而首个 full-attention
位于第 3 层。四个计划切点均允许将该读取绑定到 S0 的第 3 层 KV，只读长度。旧因果矩阵还会把
`T×T` 扩展为 `T×(past+T)`，使多 token warm append 在 `Expand` 拒绝。草稿用绝对 query/key
下标生成矩形因果 bias，保留原 padding 分支与 GQA 长度路径。用实际公开图提取的掩码子图在安装版
ORT CPU 上通过 32/1/32。正式导出应保留同一矩形掩码合同，并用真实两轮输入在实际 CPU/CUDA
入口重验。

在接回二维 token/position 入口并修正掩码的公开图草稿上，现有归并工具将 27 个 Constant
归一化为复用 initializer。四个切点均有七条 S0→S1 数据边，128 对状态端口留在各自阶段。
两条 FP16 `[B,T,5120]` 数据边之外，还有两条 FP32 `[B,T,32]` RoPE、两个 INT32 长度和
一条 FP16 `[B,24,T,L]` attention bias。batch 1、当前输入长度 `T`、总上下文长度 `L` 时，
一次前向的原始 payload 为 `20736*T + 48*T*L + 8` B。以 `T/L=32/32、1/33、32/96` 为例，
分别为 712712、22328 和 811016 B。正式材料须重验原生投影和实际线上字节。

按接回 embedding 的草稿逐个遍历 initializer 的实际消费者，得到以下角色外部权重估算。
包含两阶段各自引用的 RoPE 等数据，仍须另计状态、ORT 工作区和装配峰值。

| PP 比例 | 切点 | S0 外部权重 B | S1 外部权重 B |
| --- | --- | --- | --- |
| 1:1 | 32 | 26964261956 | 26897173508 |
| 1:2 | 21 | 18597965892 | 35263469572 |
| 3:1 | 48 | 39141440068 | 14719995396 |
| 1:3 | 16 | 14787083844 | 39074351620 |

继续沿 `NativeFilesystemSourceProvider::load` → `deriveNativeCanonicalMaterialManifest` →
`NativeFilesystemArtifactPublisher::publish` → `materializeNativeCanonicalModelFiles`。
53,861,482,496 B sidecar 由 905 个外部记录组成，最大的 embedding 和输出头单张量都超过
2 GiB。顶层 FP16 外部权重使用 uint64 区间及 1 MiB 窗口，Provider 写独立的角色 sidecar。
必须保留该文件装配入口，整图内联兼容路径有单张量及 Protobuf 序列化上限。
按该草稿预计有 51,815 个 range chunk、56,716 个 material 对象引用，manifest 约 6.28 MB、
receipt 约 23.48 MB。均在当前 65,536 条及 64 MiB 对象限制内。封存实际角色命名空间后复验长度。
冷路径还会读取所拥有的全文件和区间做摘要或校验，按实测分开预算 Requester bootstrap、
Provider assembly 和实际推理。磁盘峰值按已选权重的 fragment cache、spool 和 assembled
三者可能共存估算，例如等分时较大单角色约 80.9 GB，再加其可见的源文件、元数据及其他运行占用。

4B 的独立准备核查已确认公开候选 `onnx-community/Qwen3-4B-ONNX@ca652ef636e8b121ff4a1607c37ab578cb866987`。
`model_q4f16.onnx` 有 36 个 `GroupQueryAttention` 和 252 个 INT4 `MatMulNBits`（块 32），
72 个 KV 输入为 `FLOAT16 [batch_size,8,past_sequence_length,128]`。
终段 `logits` 是 `FLOAT [B,T,151936]`，与上游权重、激活及 KV 的半精度类型分开记录。
`NativeCanonicalRolePreparer` 使用真实图的端口事实确定终段合同，oracle 继续比较原图 FP32 logits。
图约 59.8 MB，低于 64 MiB 源图限制。两个外部权重文件需按已核验摘要逐个流式串接，把每个 initializer 的 `location`
改成同一个相对文件名，`offset` 加上原分片在合成文件中的起点，保留 `length` 并检查上下界。
合成图和 CPU 整图 session 已复验，见 [T004历史](tasks.md#t004-历史证据)。4B 的显式 KV 和
252 个 `MatMulNBits` 投影的 scale 使用 `FLOAT16`。共享 TP 路径支持由源图声明的 FP16
KV、scale 和端口。四个比例已通过真实 4B 规划预检。完整 rank 装配、跨 rank 张量的 dtype
和真实 GPU 执行仍须按 [D4](#d4--动态布局与比例试验) 复验。
[冻结上游 ONNX 目录](https://huggingface.co/onnx-community/Qwen3-4B-ONNX/tree/ca652ef636e8b121ff4a1607c37ab578cb866987/onnx)

真实 4B 图切分须处理共享词嵌入。`Transpose_778` 读取 `[151936,2560]` FP16 initializer，输出
只由尾段的 `lm_head` 使用。把该纯权重运算归给 `final-norm-head`，两段从同一原始材料准入各自
所需 initializer。`/model/layers.36/final_norm_layernorm`、`lm_head` 和最终 `Cast` 同属尾段。
原图四个切点 `18/12/27/9` 逐边核对后，除三条共享 Constant 之外，仍有两条残差/MLP 数据和三条
位置/掩码控制数据。规范化后以实际 C++ role graph 校验全部端口和 dtype，测量真实 activation，
并验证词嵌入转置结果不会成为跨主机依赖。源文件归并不改节点顺序；如果执行 Constant 规范化，
必须按最终图重新生成节点序号和规划摘要。
两条数据前沿均为 FP16 `[B,T,2560]`，batch 1、32 tokens 合计 `327680` B，控制张量另计。
实际图的 `pos_ids_reformat/Reshape` 与 `attn_mask_subgraph/Gather/Cast` 只有 dtype，未声明 rank。
已用 ONNX 通用 shape inference 在实图上补出二维位置张量与 int32 标量的 rank，位置维仍为动态。
顺序须经验证。4B 的六个 rank-one Constant 带冲突的标量 `value_info`，原样转 initializer 再推形状会报 rank 冲突。
在归并工具的 `--normalize-shapes` 中复用现有 Constant 规范化，按 initializer 真实 dtype 与维度
修正相应记录，再运行通用推断。0.6B 配方已锁定现有规范化工具文件的 SHA256，保留该工具原文件。
在冻结图可重复地生成这份 `value_info`，沿 CUDA warmup 检查动态维、mask/位置值及消费者约束；
仅有已知 rank 并不证明合成探针值可用。
已用既有 [Constant 规范化工具](../../tools/ndnsf-di/normalize_onnx_constants.py) 做不读权重的实图检查。
公开 4B 和 27B 分别转换了全部 7 和 27 个顶层 Constant，序列化后的两张图均仍低于 64 MiB。

按公开 4B 原图每段实际引用的唯一外部 initializer 区间求和，得到下列权重原始字节数。
每个切点两段共有 `788398080` B 引用，包括词嵌入和两个 RoPE 表。共享原始文件可按摘要复用，
两端各自的权重与显存预算都要计入这些引用。数值不含内嵌 initializer、ORT 分配和装配中间副本。
TP 的 catalog 应同时计入侧车和图内 initializer，实测下界见 [T006历史](tasks.md#t006-历史证据)。
实际各 rank 显存和 Provider 缓存以装配、加载和调度收据为准。

| PP 比例 | 切点 | S0 外部权重 B | S1 外部权重 B |
| --- | ---: | ---: | ---: |
| 1:1 | 18 | 1780776960 | 1780776960 |
| 1:2 | 12 | 1449984000 | 2111569920 |
| 3:1 | 27 | 2276966400 | 1284587520 |
| 1:3 | 9 | 1284587520 | 2276966400 |

共用离线工具 [merge-onnx-external-data.py](../../tools/ndnsf-di/merge-onnx-external-data.py)
消费同一源目录下的图和 sidecar。`commitments.json` 是文件 basename 到 `{"bytes":长度,"sha256":"完整摘要"}`
的映射，必须完整覆盖图和该图的全部外部文件。输出占用新目录，使用其 `receipt.json` 作为已完成标志。
默认模式只改外部权重位置和偏移。4B 显式使用 `--normalize-shapes`，合并时调用既有 Constant
规范化并修复形状信息，receipt 记录所用 ONNX 版本和转换数量。

```bash
python3 "$repo/tools/ndnsf-di/merge-onnx-external-data.py" \
  --source-root "$verified_source" --graph model_q4f16.onnx \
  --commitments "$commitments" --output "$canonical_output" --normalize-shapes
```

## D2 · 两主机部署与协议

`cluster check/up` → `deployment_config.py` 检查并冻结 → `slurm.up` 一次提交 →
`allocation.run_allocation` 验证实际获配主机集合，按角色开 srun step →
`container.execute` 核对 digest、绑定、独立 HOME 与设备可见性 → 两个 NFD、双向精确前缀路由、
Controller、ArtifactAuthority、两 Provider → Requester。每节点一个 `allocated:0`
GPU selector，仅当地 Provider 拥有。实际 UUID 与 cgroup 以 native probe 和 actor 运行证明为准。
Controller、Authority、Requester 放节点 A，S0 在 A、S1 在 B。两端应用使用各自 socket 与独立身份。
保留运行中 admission 与本次 job/node/boot 的原生和 Slurm 收据。

每台实际获配节点使用本作业独立的 NFD、TCP 监听端口和应用 Unix socket。用维护的
`slurm-apptainer` 网络管理路径，在 A 与 B 分别建立到对端已获配地址和端口的 face。
按实际角色 placement 给对端服务、同步组及 Producer 前缀注册路由，覆盖请求、反馈、选择、
响应和跨节点张量取数。同步组采用配置要求的 multicast，其他前缀检查实际生效的策略。
保存两端 face、RIB/FIB 和策略状态。在原生 0.6B CPU PP 1:1 冷暖作业中，从两端角色收据
核对对端实际发出 Interest、收回原生产者签名的 Data 并完成验证，同时按 D3 验收独立参考和退出。
连接探测、路由表与应用取数分别留证。失败时记录首个失败的方向、前缀和边界。
catalog 声明共享 `onnxruntime` 能力；`NativeV3Placement` 按已准入的 offer 和 device
绑定 CPU 或 CUDA。冻结源图和权重可在兼容设备间复用。recipe 中历史 `backend_abi`
值参与装配身份匹配，GPU 验收以实际 Provider session、设备和 kernel 证据为准。

首轮采用 `source-cache`。部署校验 `source_directory`、`source_namespace` 及 `cache-identity.json`，
`cluster._native_launch` 转换为既有 Requester `cache_compatibility` 路径。
沿用现有 source identity 的 canonical JSON 摘要生成 namespace。模型图和 initializer 放入
`payloads/sha256/<前两位>/<完整摘要>`；校验每个对象的长度和 SHA，并按 C++ owner 生成 objects。
历史基线的`Experiments/prepare-native-deployment.py --profile`只有MiniNDN选项；
历史工作树已有Slurm/profile相关改动，但源码存在不证明SIF已交付。T001核验实际远端候选的
CLI/schema和生产消费路径；仅消费可用的两节点profile，缺项转外部交付。产物从公共recipe、
资产清单和显式节点/候选参数重建，无须读取本机Spec/旧实验目录。
材料摘要、命名空间、签名者/Authority allowlist、role recipe 与本次 ABI/profile 一起核验；
输入根只读，所需 objects 及 Provider assembly/cache 在显式可写路径。
不执行 `cluster prepare` 来生成 source-cache；该命令用于 publish-stored 等支持的 prepare 合同。

在同一资产的 CPU/GPU 对照中保持 graph/initializer 与 canonical source-cache identity 相同。
在 `NativeV3Placement` 检查 generic `onnxruntime` 角色如何从已准入 offer 绑定实际 CPU 或 CUDA EP，
再沿投影和 `resolveOnnxRuntimeProviderSelection` 检查后端与设备一致性。recipe 的 `backend_abi`
参加签封和组装缓存身份，其中 `onnxruntime-cpu-v1` 还用于一条旧算子 checker 兼容条件。
切换设备时先核验该装配合同与执行选择，无需仅按设备名改写 recipe 或重新发布源资产。
如 27B 的默认域 `SimplifiedLayerNormalization` 不能通过原生装配 checker，在小图复现其域与 ABI
组合后记录checker缺口，转外部前置。用原图属性构造一个算子探针已复现差异。ONNX 1.17 checker 拒绝默认域，
ORT 1.19.2 CPU 可执行默认域并与 NumPy 参考一致；改成 `com.microsoft` 则 checker 接受而 ORT 拒绝。
现有 `ScopedOrtCompatibilityCheckerDomains` 临时改域后回退，沿实际装配入口核对其适用条件，
并以候选的 ORT 版本复验。将图中的 81 个算子永久改域会改变实际执行合同。

Requester 的原生入口把 token bundle 交给 Conversation 与 native catalog；请求、ACK/offer、选择、
授权和 role binding 走现有 CDI 链。S0 准入后执行 ORT，把 activation 作为本身前缀下签名 Data 发布；
S1 按该 exact name、digest、执行绑定、trust/authorization 检查后才能计算。S1 产出 logits，
由原生 conversation 推进 token 和 checkpoint。后续轮按新执行身份发布对象，在同一已准入会话使用状态。
退出由 allocation owner 停止角色/NFD并审计全部节点；Slurm COMPLETED、收到输出及清理成功分别记录。

例：cold 首次 S0 投影产生 32 token activation；S1 收到第一段发布的正确 Data 后方可运行。后续 decode
通常每步一个 token，最终 checkpoint 可能多一次 forward，计数以 epoch receipts 为准。若 S1 正确路由
但缺相应 grants、名字不匹配或 GPU 未准入，保留首失败与关闭证据。此结果不能计入正确性/性能样本。

## D3 · GPU 与独立 oracle

- `onnxruntime-cuda`、Provider 禁止 CPU 模型回退。ORT runner 按核验的 `hostMetadataNodes`
  处理 CPU 辅助节点。保留每 stage/rank 的 ORT profile 与实际 CUDA kernel 和 epoch 收据，证明权重计算、
  attention/递归及 logits 主计算在各自 GPU，另列核验允许的 host 形状/控制 op。
  T001 验证 profile 是否只覆盖首次 warmup，以及常驻 Session 模式是否生成 profile。主计算
  缺证据时记录取证缺口并等外部候选；只报profile实际覆盖的阶段，不把无证据的主计算算CUDA通过。
- ORT 1.31.1 的 CUDA GQA 从主机端读取第七个输入 `total_sequence_length`，类型为标量 INT32。
  4B 和 27B 修订图从同一掩码形状取得长度，计算链由其 GQA 所在层独立拥有。封存时逐层核对形状链
  的输出和消费者，防止长度值成为跨段输出。原生分类把有界的标准 ONNX 形状算子与
  `com.microsoft` 模型算子区分开，并处理未绑定的可选输出槽。GQA、权重及状态计算继续由 CUDA
  profile 核验。GPU 上对掩码求和的方案在 4B、27B 首次 warmup 均被拒绝。4B 旧切图把跨段
  长度输出交给主机 `Cast`，原生 CUDA 校验拒绝该事件。
  [ORT CUDA GQA 输入声明](https://github.com/microsoft/onnxruntime/blob/v1.31.1/onnxruntime/contrib_ops/cuda/bert/group_query_attention.cc#L58-L68) ·
  [冻结离线图配方](../../Experiments/recipes/prepare-qwen-gqa-host-shapes.py) ·
  [真机对照回执](../../evidence/spec235-tiger-4b-cpu-owner-progress.log)
- 27B 的纯文本角色分别接入原始 `attention_mask` 和二维 `position_ids`。每个 attention 层用
  原图的 `Unsqueeze` 和 `Tile` 在本层派生三轴 mRoPE 位置，供本层 query/key rotary 使用。
  封存时检查四个 PP 切分的每个角色都收到两项原始输入，且形状链和位置派生结果保持在各自层内。
  导出图的固定常量也按消费层保留原始类型和维度。角色边界检查拒绝跨段常量输入。
  [27B 运行与修订回执](../../evidence/spec235-tiger-27b-cpu-owner-progress.log)
- 续轮保持 Provider 已经提交并持有的精确 CUDA runner。等分布局的完整显存预算为每角色
  34,763 MiB，续轮追加工作集包含 workspace、KV、activation、transient 和安全余量，共
  6,477 MiB。仅使用与原固定角色相符的已签名 Provider、设备和续轮能力，并同时核对完整设备容量
  与报告的可用显存。Provider 在执行前按原 checkpoint 核验实际 runner 的 CUDA 后端、获配设备和
  角色产物。上述预算来自冻结配置，实际显存、checkpoint 接续和逐 token 结果以运行收据为准。
- 使用 [multiturn-oracle](../../examples/Spec189TwoProviderOracle.cpp) 及
  [container management oracle](../../NDNSF-DistributedInference/ndnsf_distributed_inference/ops/container.py)
  对原 operation 保存的 `allocation.json`、已冻结 deployment、boot/config/release digest 做验证。
  现有 management oracle 自动为双 GPU 节点添加 `--require-distributed-gpu`，可并用
  `--model-reference` 和按需 `--model-reference-source`；后者只能替换文件路径，来源身份必须一致。
  原部署 `operation.json` 中 `job_reference` 提供 boot/config/release ID。原 job 必须 TERMINAL、
  COMPLETED、exit 0。独立 reference job 以原 Unix owner 使用原 evidence 路径，在映射到 `$node_id`
  的原物理节点运行。`$control_python` 来自已安装同版 host wheel 的环境，命令仅在 host 执行。

  ```bash
  "$control_python" -m ndnsf_distributed_inference.ops.container \
    --deployment "$run/configuration.json" --boot-id "$boot_id" \
    --configuration-sha256 "$configuration_sha256" --release-sha256 "$release_sha256" \
    --management oracle --node "$node_id" --timeout "$oracle_budget" --model-reference \
    --require-fixed-role-conversation 32 32
  ```

  `--require-fixed-role-conversation` 可与 Slurm GPU 检查并用。它要求两轮、两固定角色和两个
  Provider，检查每轮固定输入、输出和结束原因，并从角色收据核验进程与状态接续。
  实体节点通过上述原生 Slurm oracle 和本次角色收据验证实际状态覆盖与跨节点张量传输。
  核验两轮 `newInputTokens=32`、
  `generatedTokens=32`、`declaredComputeProviders=2`，并在每个 stage 的 warm prefill 观察
  `conversationStateHit=true`、`prefixWorkAvoided=64`、`representedPrefixTokenCount=96`，
  S0 首次和追加输入范围均为 32，后续 decode 输入范围为 1。对端 activation 的实际 shape 与生产者一致。
  现有默认模式不会比较 GPU Provider 的 state 数值。材料/授权/placement 等 oracle 未覆盖的字段
  由原生执行 receipts 和定点负例补证，不能从模型 oracle 推导。
- [现有未切分 oracle](../../examples/spec220-onnx-reference-oracle.cpp) 默认 CPU ORT。先用小型
  同状态族 graph 验证真实状态 port 形状和 FP16 内核，并用冻结整图验证 CPU session 和参考资源。
  冻结 CPU 整图在 Tiger CPU allocation 执行，是 [SC-03](spec.md#需求与验收) 的逐 token 判定依据。
  CPU 路径不可用时，记录参考阻塞并等待合格的 Tiger CPU 资源。CUDA 整图只用于同前缀数值诊断，
  诊断作业绑定源图、原部署身份、独立分配的节点和 GPU UUID/cgroup，并核验实际 CUDA 执行。
  历史 management oracle 无 `--nv` 的记录保留为 CPU 范围。
- CPU ORT 的 FP16 图可能在算子间保留提升后的 FP32，分段出口则必须符合导出的 FP16 端口。
  八层同形状探针已定位到该差异，保持原整图严格比较失败。验收仍比较冻结整图，先核对实际
  EP/图变换和边界舍入，独立记录数值和状态差异。显式舍入的诊断图只用于确认机制。
- 4B 的输出接口为 FP32 logits。旧图用 FP16 执行最后的 `MatMul`，再把舍入后的结果转换为
  FP32。修订图在最后投影前转换两个输入，使该投影直接产生 FP32 logits。同一张量仍用 FP16
  存储，且全部状态端口、跨段 ABI 和 INT4 权重保持原合同。305235 已在单 GPU 对原 CPU 两轮
  完整逐 token 通过。实体双 GPU 作业 `305286` 与独立参考 `305272` 随后通过同一严格 CPU 整图验收。
- 27B 的公开 logits 保持 FP16。同一暖轮激活完整投影已验证，关闭 CUDA 低精度归约与显式 FP32 后
  回舍入都会选原 CPU 的 token 369。模式 2 是固定于实验镜像的 ONNX Runtime 测试设置。原图、
  输入、输出类型、独立 CPU 验收和现有生产默认设置继续按各自冻结版本核验。
- 冷暖会话完成使用单包的认证角色回执。较大的 PP 角色可将有序的 SHA256 状态摘要压为
  Base64 编码字节串，原生接收端恢复全部摘要后沿用原字段、回执摘要、请求、角色及 Producer
  校验。小回执沿用现有 JSON 线格式，checkpoint 和持久回执仍使用原有摘要数组。宿主 SDK
  同样在认证传输边界展开紧凑字段。实机 `306368` 记录旧大回执超时。修订镜像
  `e4e77b33` 的 27B PP 首组 `306799` 随后通过严格验收，独立 CPU 参考为 `306797`。
- 收据报告逐 token 一致、认证、前缀与 state cover。内部状态数值是否比较以实际
  oracle 字段为准。另保留 S0→S1 逻辑 bytes、NDN Data wire bytes、重发与转发计数。
  原始张量按实际 dtype 和 extent 计量。`outputPublications[].bytes` 由 `stagedWireBytes` 提供，
  表示编码 TensorBundle 大小。NDN 封包和重传统计从各自传输收据读取。
  如果 confirmed cut 是单 FP16 activation，则 `10240*T` 原始 bytes，32 token 为 327680 B，
  单 token 为 10240 B；均为推导值，最终以实际图、输出 shape 和完整依赖组核对。
  跨主机用各角色本地单调时钟测各自治理阶段；只有时钟同步和观测口径有证据才计算单向时间，
  否则保留发布至 Data 回调、消费等待和独立 RTT，避免用端到端减 ORT 当网络时间。

## D4 · 动态布局与比例试验

**共享入口。** 先复用 `Experiments/model_assets.py`、`Experiments/prepare-native-deployment.py`
和 `tests/fixtures/spec242/prepare-workload.py` 的离线材料身份、层范围、degree 及 rank 权重字段。
当前 fixture 不提供任意比率的正式 CLI，生产职责仍在 native catalog/adapter/runner。复用字段构造
和现有入口时，把模型差异放进显式 recipe、I/O 稳定契约及语义适配边界。模型资源、精度、
图端口和布局走同一部署生成、签封、准入和验收流程。校验 profile 或拒绝错误能力时用图事实，
无需为每个模型增加专属 launcher、cache、scheduler 或试验协议。D1 的卷积/递归状态处理是必要的
图 ABI 适配，只作用于确有对应端口的图。已认证材料可跨布局按摘要复用，派生角色缓存必须包含
真实切点/rank range、source/recipe、后端 ABI 与保护身份。

历史准备命令的`--profile`列表、0.6B recipe和逐层KV命名曾固定。已有显式profile草稿/改动的
资格见历史记录；T001/T004只核验远端候选是否接纳，不在本任务新增参数。可用文件引用已冻结的recipe、
原生 catalog、generation options 和 role/Provider 放置。旧 profile 名称仍走原逻辑。文件型输入用
已准备好的 catalog 和状态所有权映射，统一交给 C++ 校验。PP 带显式连续层范围，TP 带 stage/rank
权重，Python 仅按实际放置生成演员配置，不重算图边、状态名称或 rank 数学。配置内的相对路径从明确
的输入根解析，按已有 containment 与摘要校验后复制到 writable 工作目录或复用只读副本。创建凭据前
检查 recipe 与 asset manifest 同源、放置覆盖全部原生角色，以及源码和安装版入口均从显式根重建。
先让同一 0.6B 资产走旧 profile 和显式 profile，校验原生 catalog/部署等价，再接入 4B 和 27B。
显式入口使用 `--profile-file` 与 `--slurm-placement`。`assetRecipe`、`catalog` 和 `generationOptions`
各含相对于 profile 目录的 `path`、`bytes` 与 `sha256`，`providerRoles` 按放置的两个节点顺序声明。
独立核对 Requester `max_prepared_bytes`、recipe `max_source_bytes/max_assembled_bytes`、Provider
报价中的权重和状态预算。旧入口固定 `max_prepared_bytes=6417469728`，显式输入根据实际准备对象
计量约定提供有界预算。CPU 内存、GPU 显存、文件缓存和原生每次装配的峰值分别验收。
Requester 冷准备按 `2*maxSourceBytes + maxAssembledBytes + 配置和固定开销` 预留，
Provider cache 按 `maxSourceBytes + maxAssembledBytes + 65536` 预留。封存的 27B PP 1:1
配置使用 53,927,206,912 B 源上限和 108,122,869,760 B 装配上限，Requester 与 Provider
分别配置 208 GiB 和 156 GiB。逻辑准入预算、作业实际临时盘占用和 RAM 分别计量。
显式 profile 提供 `maxPreparedBytes`，并可用 `artifactCacheMaxMiB` 向两个 Provider 传现有
`--artifact-cache-max-mib`。默认 8192 MiB 覆盖不了该资产，应根据最终已封存的两项 recipe
上限和计划的并发驻留量取整配置。源预算至少覆盖完整 sidecar，装配预算还须覆盖全源材料 manifest
和元数据。继续记录实际 RSS、磁盘峰值、显存及续跑时的回收。

| 模式 | 标称比率 | 两 Provider 生效语义 |
| --- | --- | --- |
| PP | 1:1、1:2、3:1、1:3 | 连续两段，`tensor_degrees=[1,1]`。按整数层最大余数算建议切点；冻结后以显式 `layer_ranges` 和实际图前沿为准。28 层切点 14/9/21/7，36 层为 18/12/27/9，64 层为 32/21/48/16。 |
| TP | 1:1、1:2、3:1、1:3 | 一个完整 stage，`tensor_degrees=[2]`，给 stage 声明显式 `tensor_rank_weights_by_role` 和两份 rank 制品。使用未展开 stage 的 ingress/egress 或默认值，由 planner 绑定第一个/最后一个 rank。显式权重走 SOURCE V2，两成员覆盖所有层；核对每层实际 head/group、通道、端口、量化块、双向 partial 与 SUM。旧未指定比例入口继续兼容。 |

TP 有状态子图在自身签名含完整原始位置输入时，沿用父角色已认证的位置策略及当前生成 lineage。
只消费派生位置张量的子图使用已签封的 step slot。部分出现原始位置输入违反签名契约，装载时拒绝。
整源角色的初始化数据预算按实际引用项去重，计入外部权重与图内张量。分片驻留预算按原生入口的实际装载核验。

按 `模型资产摘要 × 模式 × 有序比例 × 设备` 定位一格。第一个比例分量始终对应逻辑 S0 或
rank 0。记录 A/B 物理主机、GPU UUID 和实际 placement，仍以逻辑顺序解释比例。
记录原生端最终产生的层范围和各张量 rank 范围，尤其是按整数层、KV 组和量化块取整后的偏差。
相邻标称比例若量化到完全相同的实际布局，保留各自的验证结论，在性能分析里标明重复布局。

PP 切点按真实 layer type 绑定阶段状态。27B 的非 4 倍数切点可能改变两段各类状态数量，
由 graph manifest 验证；各状态已被整图 ABI 聚合时，只能使用实际覆盖该切点可分的端口，
若现有exporter未提供可切分状态，则该格记录ABI缺口，等待外部交付可复用整图。
有调整端口的布局若须生成新的整图，其 PP/TP 比较先验证材料同源、语义等价并明确比较范围；
性能归因优先使用同一个冻结源图，无法匹配时独立列结果。首轮 32/32 与后续非等分之间不改网络。

原生 TP 是当前最重要的能力边界。现在的
[`NativeRequestCatalog`](../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.cpp)
把带显式权重的单 stage 交给 `lowerSourceHybrid`。当前
[`native-qwen-tensor-split.cpp`](../../NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.cpp)
要求源码中相关 `GroupQueryAttention`、`com.microsoft::MatMulNBits`、合规 INT4 分组/块和完整层投影，
按实际 KV 组和 FFN 量化粒度分配，不从 hidden size 倒推。8 个有效 KV 组时示例为
1:1→4/4、1:2→3/5、3:1→6/2、1:3→2/6。逐格按实际图求范围，拒绝空 shard、
重复或缺失覆盖。Qwen3.6-27B 的首轮 FP16 混合注意力图未满足现有 TP 合同。
0.6B/4B 的 FP16 图也不具备当前 INT4 TP 投影的前置条件。
对 4B `q4f16`，用同一 adapter 的小图先验证 `verifyQwenTpRankEntries` 下的 GQA/KV 与
`MatMulNBits` scale 契约，以及 `applyQwenTpRankSlices` 的 scale 切片和物理长度。由图中已验的
scalar type 计算量化 scale 的每元素字节数，保留 INT4 权重打包和块边界。沿 slot facts 到
Provider bundle、跨 rank partial 和 SUM 逐一核对类型与累加策略。单改 KV dtype 无法解锁这张图。
`sliceInt4Scales` 的调用点和签封校验使用源图中的每元素字节宽度。SOURCE V2 的
`sourceStepSlot` 从图事实读取 dtype。`sumTensorBundleViews` 按已签封的 contribution
顺序使用 FP32 累加 FP16 partial，仅在输出时转换为 FP16。核对 FP32 原结果、半精度边界、
错类型及缺贡献拒绝。实际 4B 切片按
未切分同精度参考校验。若当前后端无法兑现该合同，保留真实拒绝与未跑项。

TP GPU 取证先用现有 C++ fixture 验收缺 child、重复 profile 路径和坏设备的拒绝行为，
再用 0.6B 两 rank 实跑验证。`NativeEntryRunner::executionEvidenceSnapshot` 聚合每个计算
child 的 profile/node identity，绑定 rank、entry、请求、设备及唯一 profile 名。
`multiturn-oracle` 逐模型节点核对 role 与 CUDA kernel，SUM 等非模型计算继续单独计量。
`ExecutionEvidence` 已有节点清单合并接口。按 sealed entry 集合核验 child 及其完整 profile 来源，
再形成rank级收据。现有单entry v1与多entry取证的实际支持必须按交付候选验证；
检查序列化、readiness及`validateGpuExecution`是否逐entry绑定请求轮次与GPU，并明确拒绝
缺entry、跨profile冒用或未分配设备。旧候选的缺字段/接线作为外部前置；T007 的变化由 D5 承接。`KVCache@8027f6c6b` 有单 runner 的
`ExecutionEvidence` 与 oracle，该提交无 `NativeEntryRunner` 实现可直接移植。
预期 entry 集来自准入后的 `CALL_SUBGRAPH` 步骤与 sealed entry 表。`ProviderRoleWorker` 已为执行的
步骤记 `stepId/entryId` 和后端耗时，用来对照实际覆盖和计时。仅从报告出来的 profile 或耗时行推导
预期集合，会把漏执行或漏取证的 entry 一起漏掉。
CUDA 子图有生产者依赖时另查首次探针。当前 `warmupDeferredDependencyInput` 仅对 CPU 生效，
CUDA 仍需实际 warmup。若工作负载的边界形状无法生成合法探针，从原生入口保留失败，先验证
真实依赖准入后的计算和profile能否构成同等证据；readiness修复交外部候选，CPU跳过语义不能作CUDA通过条件。

执行矩阵时先跑每个模型 PP 1:1。通过后验证其不等分 PP，随后静态检查 TP 图并用
TP 1:1验实际跨节点partial、SUM、rank角色和独立输出，再上不等分TP。只有共用adapter
真实入口的明确拒绝才能支持NOT_SUPPORTED；尚未执行时保持NOT_RUN。优先复用已支持的同模型INT4图，
并重跑该精度的 PP 对照。旧批次保留首个生产拒绝和能力缺口。指定的 27B FP16 TP 与
Hybrid 后续支持由 D5/T007 承接。
未执行的格保持NOT_RUN；只有真实原生入口的明确拒绝才记NOT_SUPPORTED，保留原证据与待办。

矩阵每格固定模型 revision、源图、dtype/量化、输入/生成、候选、两主机/GPU 型号及网络条件。
目标记录每种模式的原生跨节点对象与时延；PP 分离 S0→S1 activation 和 S1→S0 token 反馈，
TP分离逐层partial、SUM等待及跨rank载荷。GPU资源不足或排队时按P1同轮申请Tiger CPU，
推进三模型中可接纳的准备、参考与CPU实验；不同设备、不同精度或不同 fixture 的数据分栏，CPU 证据不能替代本轮 CUDA 资格。

## D5 · 27B FP16 TP 与 Hybrid 共用路径

<a id="d5-baseline"></a>

### 源码基线与首个边界

初次静态设计固定远端 `Experimental@be40696752e10977be922d567ff4ab42d2a77641`。
在隔离 Git 库以 `git fetch --depth=1 --filter=blob:none origin refs/heads/Experimental` 拉取，
用提交树校验查阅的 61 份源码和注册文件（含本次补查的装配、readiness、codec 与 oracle）。
当前工作树的 CodeGraph 用于定位，结论以拉取的源码为准。
后续候选合入 `Experimental@bc8d4fa1c250e7969149defc5a377ce329cfe6f2`。已出镜像的
候选为 `e9f746377`，紧凑投影修复封存为 `78e70ec6f`。2026-12-02 拉取的
`Experimental@8f719e8ca` 已改动共享 runtime 和 Tiger 打包入口，本轮继续使用已有 27B 证据的冻结基线，
以便针对相同产品路径验证这次修复。实际构建、验收和重试见 [T007](tasks.md#t007)。
历史冻结候选的 27B TP 拒绝来自 305087。初审基线的旧 `QWEN` 路径中
`NativeRequestCatalog::loadImpl` 的 Qwen TP/加权 Hybrid 冷路径仍调用
`deriveQwenTpShape`，恢复路径调用 `deriveQwenTpShapeFromGraphMetadata`，再由
`NativeQwenLayerSplit::lowerSourceHybrid` 投影；旧 INT4 算子提取仍拒绝空 `MatMulNBits` 集合。
这是源码上的首个限制，不能通过删掉拒绝或伪造算子身份解决。

同一提交的 `ONNX_SOURCE` 已有有界 block program，但这里还有后继断点：

- **入口与拓扑。** `NativeRequestCatalog.cpp:883–888` 仅在 HYBRID 且有前缀/后缀的合同下接纳
  attention windows，`buildNativeSourceBlockEntries` 还要求每个 FFN 前有一组 self/cross。通用纯 TP 构造还要求既有的 `tensorPlan`，其现有形状/资源路径不能代替
  27B 的有状态入口。`NativeSourcePartitionStrategy.cpp:39–50,80–255` 把 Hybrid 固定为
  `[prefix, rank0, rank1, suffix]`，并要求两个 handoff。它无法表达本任务的两角色或三角色拓扑。
- **材料、dtype 和状态。** `NativeRequestCatalog.cpp:130–138,995–1008` 的 frontier 与 FFN 路径要求
  固定 FP32，FFN 还匹配 up→GELU→down。adapter 的 initializer 宽度只接纳 FLOAT，CALL 读写只接纳
  FLOAT/INT64 及静态维度。当前 block steps 不生成逐 entry 的 `localStateSlots`；
  通用目录也不会像 source-defined 路径自动绑定 rank 状态。
  `referenceOnly` 入口直接报 `DI_NATIVE_PREPARATION_REFERENCE_RESTORE_UNSUPPORTED`。
  `RegistryNativeModelRunnerFactory::create` 的 source program 分支从 recipe 和文件表恢复 entry，
  却不填写 `stateSuccessorByInputGraphName`，后续 child 工厂会把它当无状态模型，清掉继承状态字段。
- **归约与验收。** `ProviderRoleWorker.cpp:1695–1723` 的 V2 异名 SUM 仅接纳 FP32；
  `TensorBundleCodec.cpp:1223–1310` 已支持 Float16 累加及一次舍入。保留后者。
  `examples/Spec189TwoProviderOracle.cpp:3770–3773` 的 fixed Slurm 入口要求恰好两个角色和放置，
  三角色 Hybrid 会在验收入口拒绝，现有 exact 模式的 MiniNDN/Qwen 前置也不适用。

历史 `origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421` 的 Qwen native planner、
来源变换及测试目录中未找到同等 FP16 混合注意力 TP 实现或回归，因此不能当作漏移植；
仍复用其真实状态接续契约。后续以实际 27B 图生成布局并核对状态端口，实机两轮状态材料仍按 D5 验收。

<a id="d5-shared-contract"></a>

### 一套按图能力分派的分片契约

对同族且语义相同的模型，规划、装配、状态接续和验收共享同一个入口及执行流程。
输入是 D1/D3 冻结的 ONNX 图、权重和布局配置，输出是同一套签封角色、entry、step、
依赖边、张量合同和资源预算。层区间、权重矩阵、头数和预算从图事实与配置推导。
FP16、FP32 和 INT4 的区别由共用投影检查和切片函数处理。标准稠密矩阵用元素宽度，
MatMulNBits 用经检查的 K/N 和打包块、scale、对齐规则。上层以相同的语义投影、状态轴
和角色合同组织 CALL/SUM。不同算子拓扑只扩展真实语义区域的验证与 lowering。
现有 0.6B PP 和 4B INT4 TP 用例覆盖历史行为。迁移量化投影到共享入口时，保留这些
回归，并验证不同模型宽度及编码访问同一入口，连同各自对齐拒绝。历史 0.6B TP 探针
305087 被拒，其导出图接纳仍以实际算子和状态合同为准。

历史 PP 作业 307126 绑定 Tiger 资产 305755 的 model.text.onnx，原始 SHA256
1b4c20e541bc28dee8ba39f668245e5e542790088cc93da30d9ef57e6b84a752，canonical graph SHA256
26811194b286c7e0d0c698f45174f5551150a57fe53a62b51338e57fe963764b。下方早期图事实用于
分析导出结构。在 Tiger 原地校验了该图的 SHA256 与 2,243 个节点、131 个输入和 129 个输出。
检查每个相关算子的输入连线、常量和 FP16 prev/successor，16 个全注意力层的逐头 Q 门控，
48 个线性注意力层的 Q/K/V 卷积分段、状态轴与门控归一化权重维度均通过。
在 `onnx-node-1122` 前切分时，跨 stage 的源图边界为 `onnx-node-1121` 的两个 FP16 输出，
形状均为 `[batch_size, sequence_length, 5120]`。batch 1 时两者共 20,480 B/token，
32-token prefill 为 655,360 B，均为逻辑张量大小。实际传输字节由对应部署运行采集。
原地复核该切点前后各有 16 个 KV、24 个卷积、24 个递归状态 successor，均由该段的原 ONNX 节点生成。
状态输入的动态符号为 `batch_size` 和 `past_sequence_length`，与独立整图参考的形状解析一致。
实际分片内核与数值判据仍须验证。

门控 MLP 以实际六节点区域接入现有 FFN recipe。catalog 的 `up_node` 锚定区域的第一个
投影，对正式图为 gate，`down_node` 锚定末端投影。可选的 `parallelWeight` 绑定紧随 gate
的 up 投影。两个投影按同一输出通道区间切片，down 按对应输入通道切片，Provider 继续
使用现有的 partial 和 SUM。规划和装配复核 Sigmoid、两次乘法及其实际操作数。
能力 `onnx-source-gated-ffn-v1` 随该 recipe 参与放置；已有 GELU recipe 字节布局不增加字段。
在 Tiger 原地确认正式 FP16 图全部 64 个 MLP 使用此连线，本地冻结 4B INT4 图的 36 个
MLP 经连线检查也使用同一结构。

纯 TP 1:1 为单 stage 覆盖 `[0,64)`、degree `[2]`，指定唯一最终采样所有者。
Hybrid 初始布局为 PP 切点 32、stage `[0,32)` 和 `[32,64)`、degree `[2,1]`，
共享同一份源制品和两 rank stage 规则。stage 0 先按计划完成归约，再由唯一已签封 owner
发布 stage 1 的完整激活；stage 1 独占 tail、logits 和采样。两种布局共享位置、掩码、
token feedback 与 checkpoint 协议。实际边界端口按冻结部署资产核对，不由层号推导端口。
TP 用两个物理节点各一个独占 GPU Provider。Hybrid 首批固定三个物理节点，各一张独占同型号 GPU
及一个角色。资源不足保持待验，不以临时同卡共置通过首批。三节点 Hybrid 的结果仅按实配资源描述，
与双节点 TP/PP 的差异同时受硬件数量和拓扑影响。
首批只交付等分 TP 与一个含真实 TP 和 PP 边界的 Hybrid，不承诺不等分矩阵。

<a id="d5-call-chain"></a>

### 沿生产调用链的改动和不变量

以下核心类在 `NDNSF-DistributedInference/cpp/`，示例和测试路径相对仓库根。表内写明改动或保留的接口。
如现有字段确实无法携带真实语义，先在其当前 owner 扩展并同步读写方；不得引入按模型大小
分派的平行状态机。仅在冻结图证明需要时新增或调整内部类型/签名，编码前把其输入输出和
版本兼容补入本节。

| 调用边界与拥有者 | 处置、数据传递与失败 |
| --- | --- |
| `DI_NativeRequester` / `Runtime` / `User` / `Conversation` | **复用。** `prepareMainModel` 经已有准备入口到 `Runtime` 中的目录加载，`user.openConversation` 消费准备对象。配置给出层区间和 degree。保持 Qwen tokenizer、位置及会话输入合同，规划策略变化不改变模型适配语义。运行时按同一已绑定源图与父 checkpoint 构造两轮，不在 CLI 按模型或大小构造路径。 |
| `NativeRequestCatalog::loadImpl` / `buildNativeSourceBlockEntries`（`NativeRequestCatalog.cpp`） | **修改。** 保留 `load`、`loadImpl` 现有签名。以验真的区域、dtype/维度、状态 ABI 和声明的布局填充下方通用 profile。使用真实 use-def 校验投影/门控/激活覆盖，不能给 27B 伪填邻接 GELU 或 self/cross。按拓扑序消费带类型的语义区域；既有成对 self/cross 配置映射到相同内部表示。统一入口检查所选语义投影的真实编码。仅打包权重切片需要 MatMulNBits 的相关属性和对齐。通用有状态 block 的准备 metadata 要持久化恢复所需区域/端口/状态事实并绑定源摘要，对已支持的有状态 block 改造 `referenceOnly` 分支，从已验证 metadata 同路重导；如果不足则明确拒绝，不能伪造 `step_template_v2`。区分冷读源图、无原图的已准备制品重开、已认证暖轮状态恢复三个边界。 |
| `NativeQwenLayerSplit` / `native-qwen-tensor-split.cpp` | **迁移语义事实，保留现有调用合同。** 将 Qwen 已验证的 attention、状态与 MLP 区域 facts 交给通用 planner。密集 FP16 与打包 INT4 共享投影规划、角色与 CALL 执行，由通用切片器处理各自权重布局。迁移后用现有 0.6B/4B 与 FP16 回归核对行为。 |
| `NativeSourcePartitionProfile` → `NativeSourcePartitionStrategy::{enumerateImpl,buildBlockSteps}` | **修改。** profile 拥有有序 stage 窗口、stage 的 rank/单元列表和 ingress、末端归约、PP 交付、采样 owner。构造器按显式所有权和角色集验拓扑，`buildBlockSteps` 用这些事实替换 `roles[rank+1]` 及强制两次 handoff。纯 TP 的入口/尾部属于已有 rank；三角色 Hybrid 的首段 rank 兼任相应前缀，末段单元承担后缀，仅新增一次 stage 间交付。旧四角色配置解析成原等价布局，保留原成功与拒绝。输出带完整区间/角色 coverage、CALL、SUM 和依赖边；layout digest 绑定实际端口和分片轴，不能沿用只写固定标签的 layout。 |
| `NativeOnnxSourceTransformV1`、`NativeOnnxSourceEntryProgramV1::validateRank`、`NativeOnnxEntryPort::validateSourceTensor` → `native-onnx-source-transform.cpp` | **修改。** 同步 `computeTensorBoundaryDigest`、源端口核验、FP16 initializer width、CALL value info 与实际 lowering。对确有的动态轴绑定有界符号和同一请求的实际值，保留静态切分轴；不把动态端口伪造为正定长。每种投影必须证明权重块、端口和 state successor 的轴一致：列分片按完整 head/group，行分片输出同形 partial，bias 由签封 owner 计一次。若跨片数学关系或状态轴无法证明，先拒绝该区域，D5 保持 DRAFT；不能默认复制或简单均分卷积/递归状态。 |
| `bindCatalogStateContracts` → `NativeCanonicalRolePreparer::{bindStateContracts,prepare}` | **修改。** 源 state 名/轴和物理 rank 端口分开验：先校验原图 prev/next 配对，再把每个语义状态按实际分片映射到唯一 role+entry+localStateSlot 及其 successor。计划用该表填每个有状态 CALL，非状态 entry 无 state slot。不能沿 stage→role 映射把整层状态复制给两个 rank。按角色从实际权重、状态、激活、workspace、装配瞬态求预算；不能沿用现有 CPU-only 或固定小预算，也不能被 stage 级资源表覆盖。 |
| `NativeCanonicalOnnxAssembler` → `NativeOnnxRecipeAssembler` / `NativeRunnerPreparation` → `RegistryNativeModelRunnerFactory::create` / `NativeProviderReadiness` | **装配和 readiness 对账。** 以 `validateRank` 的同一源序号、权重区间和 entry 合同选现有 lowering/materialization 分支，核对产物表、每个 child 的真实输入和 state successor 后再发布或允许命中。source program 的已准入 role/entry 合同携带逐 entry 的 graph-name↔slot 和 prev→successor，工厂在创建 child 前对照已签封 step/实际端口重建 `NativeSubgraphEntryContract`，填 `stateSuccessorByInputGraphName` 并验证其覆盖；空 map 只允许已证明无状态的 entry。冷装配和缓存重开读取同一合同；按源摘要、角色、range、变换、端口、状态和 recipe 计算身份。缺失或异源表项不得复用缓存。继续绑定实际已分配 CUDA；首轮依赖未到不伪造输入或把 CPU 诊断当 GPU 证明，warmup 若缺合法 ABI 保持明确拒绝。 |
| `NativeRequestPlanner` / `NativeV3Placement` → `NativePlanSealer::sealCore` / `NativeExecutionPlanJson` → `NativeProviderHandler` | **复用并核对必要字段。** ACK 后将候选的每角色/entry 及真实 offer 绑定到设备、授权、接收方。签封输入/输出 slot、源/目标、dtype/shape、layout、完整 state 与归约输入、唯一终端。Provider 从 Selection 核对同一已签封图和自己的权限/角色后才能准备或执行。若已有字段不足才连同 writer、reader、缓存身份和旧格式读回一起改；保留原 Named Data、认证和失败边界。 |
| `NativeGroupProjectionBuilder` → `NativeRequestPlanner` → `NativeProviderHandler` → `roleSpecFromSelectionProjectionV3` | CPU TP `314966` 在 `ACK_CLOSED` 命中旧逐操作展开估算。宽投影也曾在 `validateNativeRoleDataflowContractV3` 对紧凑 endpoint range 的旧条数估算处拒绝。builder 生成 `GroupOperationRunV1`，协调器继续按规范签名字节和实际 capability 线长验收。投影校验器核对 base endpoint、stride、轮次、摘要和溢出。Requester 走 V3 紧凑 Selection，Provider 绑定已验证的 fixed role 后只派生当前轮端点。保留 V3 实际线长与既有 binding 检查、显式展开的分配前检查，以及接收端的签名、成员、操作和密钥验证。回归覆盖 32 token、8,481 个逻辑操作、最终合法反馈及越界拒绝。 |
| `runNativeEpochCoordinator` → `ProviderRoleWorker::{admitFetchedStepInput,runSealedSteps}` → `NativeEntryRunner::run` | **复用调度，修改受限校验。** SUM 进入前逐贡献验证已有 producer、请求、attempt、epoch、slot/dtype/shape/layout，异名适配只规范已校验的本地 view。Float16 委托现有 `sumTensorBundleViews` 用 Float32 累加并一次舍入，无第二套归约。每个 rank 先执行可用本地 CALL 和发布 partial，已有异步依赖路径继续在缺远端输入时等待；不占住对端形成输入所需的执行资源。接收方拒绝缺、错、冲突贡献。末端给每个已签封接收单元发反馈，只由采样 owner 发 token；最后 token 后仍执行 `CHECKPOINT_FINALIZE`。 |
| `NativeEntryRunner::{supportsConversationStateTransfer,promoteSessionStateToConversation,restoreConversationState}` / `NativeProviderHandler` 的 `runtime.stageDecodeStatePromotion` / `NativeInferenceClient` | **复用状态协议并补证。** 由 `stateSuccessorByInputGraphName` 辨认有状态 child。禁止有状态 child 走 `releaseAfterCall`；实际 resident/cache 预算覆盖同时存活 child。按 `conversationKey/entryId` 汇聚，任何 child promotion 失败回滚本次已提升的对象；restore 部分失败只撤本次 session 绑定，保留旧 checkpoint。`collectConversationReceipts` 收齐签封角色的暂存回执；`commitProviderState` 发布 COMMIT，`waitConversationCommitAcks` 验证各角色对同一 checkpoint 的确认，然后交由下一行的协调器发布。 |
| `NativeConversationCoordinator::{prepareCheckpoint,commitTurn}` → `NativeProviderHandler` 的控制处理 | **复用提交边界。** `commitTurn` 在提升后重验父状态；请求端的 `durableCommitGate` 检查取消和期限，发布函数先追加已配置 journal 再更新会话记录。发布前失败触发补偿；ROLLBACK 的发送是尽力而为，测试须观察已收到控制的角色撤销相应 successor、旧父状态可恢复，并核对未送达时的保留期限。发布后发送 FINALIZE 关闭补偿窗口；丢失 FINALIZE 时 Provider 将已提交 successor 保留至原期限。此控制与最后一次解码的 `CHECKPOINT_FINALIZE` 分属不同阶段。 |
| `NativeEntryRunner::executionEvidenceSnapshot` / `ExecutionEvidence` → `examples/Spec189TwoProviderOracle.cpp` / `spec220-onnx-reference-oracle.cpp` | **修改同一 installed `multiturn-oracle`。** fixed Slurm 验收对来自冻结配置的预期 role 集、签封 plan 和实际回执做精确等值比对，接纳既有双角色和已声明的三角色 Hybrid；不放宽旧两节点专用模式。按实际请求/attempt/turn 核对 GPU 和已执行的 entry 全集，三节点 Hybrid 要求三个预期的角色/节点/设备身份精确匹配。相同 resident CUDA session 的冷 profile 可沿现有规则证明算子归属；暖轮仍须以本轮 request/attempt/entry 的实际完成证据和同一 session/GPU 绑定证明执行。readiness、仅 offer 能力或仅旧 profile 都不能充当计算证据。缺 profile、来源错绑定和主计算回退明确失败。模型参考继续执行未切分图，不借用待测分片或规约实现；单独核对两轮输出、状态端口、认证 checkpoint 和每节点退出。 |
| `OnnxRuntimeModelRunner::sampleKvState` → `OnnxKvStateProbe` → `CompleteKvReplay` | 完整采集复用原生张量批量读回，写入有字节上限的私有 CBOR 记录。原始 dtype、shape、值与请求、角色、epoch 等谱系一并保存。独立参考索引记录后逐批读取，继续读取历史 JSON 证据。Slurm 固定会话在声明完整采集时要求所有 Provider 提供只读记录；少任一角色即拒绝。 |
| `spec220::oracle` 内部的 `CompleteKvReplay::{loadEvidence,compare,finish}` | **修改独立数值比较。** 由冻结原图的 state successor、`LinearAttention` 头属性与 `Split`、`Transpose`、`CausalConvWithState` 连线建立参考坐标；递归状态按值头连续分片，卷积状态分别定位到原图的 Q、K、V 三段，保留已有 BNSH 等分用例。按角色核对 dtype、shape 和完整覆盖，两轮分别登记预期和实比数量、最大误差及首个错位坐标。空 capture 会跳过比较，`referenceStateDigests` 仅来自整图参考。要求数值覆盖的用例对空、漏、重、错轴及超出采集预算明确失败。 |
| `model-contracts`、`spec242-hybrid-cut-tests`、`di-core-operation-closure`、`multiturn-oracle` | **用现有所有者注册。** `di-native-planning.t.cpp` 验同结构不同 extent、2/3/旧四角色映射、冷/恢复计划等价与错误布局拒绝；`di-hybrid-cut.t.cpp` 验真实 FP16 CALL/SUM、stateful child 保留、缺 rank、错谱系、部分 restore 及取消清理；在 `di-core-operation-closure` 的生产请求端/Provider fixture 验三角色部分确认、确认齐全但 journal 写入失败，以及持久发布后丢失 FINALIZE，分别断言父状态、后继可见性与资源释放；同一 oracle 验三角色含缺/多/错回执及错 GPU。同步 `tests/wscript` / `tests/check-profiles.json` 中实际 selector 和原有 Waf installer 闭包。 |

### 用一组 Hybrid 冷暖请求走通边界

1. 冻结输入是 32 个 token。若 FP16 图落入旧入口，它会在目录阶段拒绝；正确的新入口以
   `[0,32):[rank0,rank1]`、`[32,64):[tail]` 产生唯一候选。三个角色的已准入 offer、设备预算或权限不完整则不产生 Selection。
2. 选定后两个 rank 先消费已准入的入口/局部步骤，生成该 step 的 partial。接收者持有明确的
   本地和远端 producer slot，齐全才 SUM。某 rank 缺贡献或来自旧 epoch 时，后续 tail 不运行。
   首段最终归约完成才由签封 owner 发布完整激活，tail 验证后计算并采样；
   两个 rank 都按各自签封 feedback 边推进。同一组分片规则在纯 TP 下将 tail 绑定至现有 rank。
3. 冷轮交付 32 个生成 token 后仍做最后状态推进。三个角色和各自 stateful child 都成功、受保护
   commit ack 齐全且请求端 journal 追加与会话记录发布成功，才公开 64-token checkpoint。提交不完整或失败不产生可复用的父状态，
   由既有 ROLLBACK 处理本次状态；三角色部分提交下的撤销与父状态保留须由负例证明。若暖轮 restore 中某 child 失败，旧 64-token checkpoint 保持可读。
4. 暖轮成功复用 64 个 token 后仅追加 32 输入并再生成 32，提交 128-token checkpoint。
   参考比对实际输出、两轮状态及每个候选 entry 的 CUDA 证据。额外/缺失角色、漏 entry、
   只有旧 profile 而没有本轮计算证据，或强制清理均不得算通过。这里是设计手推，不是已运行结果。

按正式图的状态端口和两个冻结前缀范围（32–64、96–128，每轮 33 次）计算，纯 TP 每 rank 的
FP16 状态有效载荷冷轮 1,346,273,280 B、暖轮 1,415,479,296 B。Hybrid 每个首段 rank 分别为
673,136,640 B、707,739,648 B，尾段分别为 1,346,273,280 B、1,415,479,296 B。两种布局所有
角色合计均为 5,523,505,152 B。形状、谱系、封装和文件系统开销另计。按每有状态层每次写一份
记录，纯 TP 每 rank 可达 4,224 份。正式覆盖需要紧凑带类型的状态记录、批量 CUDA 读回和有界
逐批参考比较；普通片段采样和仅有摘要的回执不满足逐值要求。保留原逐值容差。

### 早期 27B 导出图的已核对事实（2026-12-01）

以下事实来自冻结的 27B FP16 图在 Tiger 上的原生布局诊断（作业 304438，
`evidence/spec235-tiger-27b-layout-diag-304438.json`）与同批 304414/304431 的资产核验：

- 图规模：131 个输入、129 个输出、**1,813 个节点**、901 个外部权重区间，侧车
  53,860,098,048 B（SHA256 `630fdcfa…`）；`headDim=256`、`specializedKvDimensions=64`
  （text-boundary 元数据）。
- 64 层分两类：**16 个全注意力层**（层号 3,7,…,63）各带
  `past_key_values.<layer>.key/value` 一对状态；**48 个线性注意力层**各带
  conv 与 recurrent 两组递归状态（层号 0,1,2,4,5,6,8,… 的其余所有层）。
  合计 128 个状态端口 = 16×2（KV）+ 48×2（conv/recurrent）。
- 两段布局（`[0,32)`、`[32,64)`）的 stage 字段集一致：`role/nodeIndices/inputNames/
  outputNames/consumedInitializerBytes`；每层匹配到的端口数为 2（`matchedPortsByLayer`）。
- 每层必须按类核对：全注意力层验证 Q/K/V/O 与 head 轴的整头切分及 KV 轴；
  线性注意力层验证 conv 的通道轴与 recurrent 的状态轴，二者不接受同一套等分规则。

**状态端口的实际 dtype/形状已从冻结图本身取得**（2026-12-01，本地解析 `model.onnx`
的 GraphProto，无模型副本、无集群作业；结果存
[`evidence/spec235-27b-frozen-graph-ports.json`](../../evidence/spec235-27b-frozen-graph-ports.json)）：

| 类别 | 数量 | dtype | 形状（含动态轴） |
| --- | --- | --- | --- |
| 全注意力 KV（`past_key_values.<3,7,…,63>.{key,value}`） | 32 | float16 | `[batch, 4, seq, head_dim]`（轴 1 = 4 个 KV head，轴 2/3 动态） |
| 线性注意力 conv（`past.<layer>.conv`） | 48 | float16 | `[batch, 10240, 3]`（状态通道 10240、卷积核 3） |
| 线性注意力 recurrent（`past.<layer>.recurrent`） | 48 | float16 | `[batch, 48, 128, 128]`（48 个状态头 × 128×128） |

合计 **128 个状态端口** = 32 + 96，与诊断作业 304438 的端口计数一致；三类状态都在物理轴 1 上切分，区间单位不同。KV 以 4 个 KV head 为单位，conv 按约定的
Q/K/V 通道分段，recurrent 以 48 个状态头为单位。

**逐层投影 extent 也已从同一 GraphProto 取得**（
[`evidence/spec235-27b-layer-extents.json`](../../evidence/spec235-27b-layer-extents.json)）：

| 层类 | 投影 | 权重形状 `[K, N]` | TP 切分轴 |
| --- | --- | --- | --- |
| 全注意力（16 层） | `q_proj` | `[5120, 12288]` | 输出轴 N；`GroupQueryAttention` 声明 `num_heads=24`、`kv_num_heads=4`、`head_dim=256`，Reshape [0,0,24,512] 后在末轴 Split [256,256]，每头内连续存放内容与门控。每 rank 取完整 Q/KV 组 |
| | `k_proj` / `v_proj` | `[5120, 1024]` | 输出轴 N = 4×256（只能 2+2） |
| | `o_proj` | `[6144, 5120]` | 输入轴 K = 6144 |
| | `gate_proj` / `up_proj` | `[5120, 17408]` | 输出轴 N（FFN 通道） |
| | `down_proj` | `[17408, 5120]` | 输入轴 K（FFN 通道） |
| 线性注意力（48 层） | `qkv_proj` | `[5120, 10240]` | 输出轴 N = 10240 |
| | `z_proj` / `out_proj` | `[5120, 6144]` / `[6144, 5120]` | `z_proj` N=6144，`out_proj` K=6144 |
| | `a_proj` / `b_proj` | `[5120, 48]` | 输出轴 N = 48（极小，单独规则） |
| | `conv1d` | `[10240, 1, 4]` | 输出通道 10240，与 `past.*.conv` 的 10240 通道对齐 |
| | `gate_proj` / `up_proj` / `down_proj` | 同上 | FFN 通道 17408 |

在早期图 f5acef00d81d… 的 use-def 链中，线性层先把投影转置成通道维，进入
CausalConvWithState，转回后在尾轴按 [2048,2048,6144] 分成 Q、K、V。
两个相等 rank 各从 Q/K/V 取半段，并按原顺序组成 rank-local 投影、卷积参数与卷积状态。
rank 0 的源通道区间为 [0,1024)、[2048,3072)、[4096,7168)，rank 1 取各段补集。
输入和 successor 沿同一坐标切片。线性算子声明 16 个 Q/K 头及 48 个值状态头，各 rank
取完整 8 个 Q/K 头和 24 个对应值头。ORT 1.26.0 的 CUDA 实现按值状态头独立更新，
以整除比例查找本组 K/Q 头。由该索引推导，按三值头对应一 Q/K 头的组界切分时，
两 rank 的局部索引可复现整图的头归属。
[ORT 1.26.0 CUDA LinearAttention 实现](https://github.com/microsoft/onnxruntime/blob/v1.26.0/onnxruntime/contrib_ops/cuda/bert/linear_attention_impl.cu#L63)
实际 lowering 须改写 Split、Reshape 和融合算子头数，
验证各 rank CUDA 内核、门控归一化是否按头独立，以及两轮状态覆盖和行分片归约。
正式 PP 图曾复制各层的共享常量，匹配应沿实际常量输入和消费者验证。

正式图 `1b4c20e5…` 的 48 个线性层已在 Tiger 原地核对。各层投影、卷积和门控输入共用同一
隐藏状态，Q/K 自同一个三段 Split，经 `[0,0,16,128]` Reshape、沿单头末轴的
`LpNormalization` 和 `[0,0,2048]` 展平进入递归，Q 再乘标量。V 直接使用第三段。
`LinearAttentionGate` 生成两份逐值头控制，`GatedRMSNorm` 共享 128 元素权重。
rank 切分按完整 Q/K 与值头组，卷积通道按原有 Q/K/V 次序拼接各段，递归状态沿值头轴切分。
同一 `1b4c20e5…` 图的 64 个注意力区间和随后的 FFN 已逐层核对。32/32 对应原图序号
`1122`，是后段的首个节点。状态输入只由各自状态算子消费，分片算术需要的形状常量均能由
对应窗口提供。该检查读取原图元数据，待通过正式候选的装配和运行验证。

`attention-grouped-query` 降图以 KV 头为区间单位，绑定原图的 past K/V 和 present K/V 四个
端口。Q 每个 KV 组拥有相应比例的完整查询头。带门控的 Q 权重按每头内容及门控一起切，
K/V 权重取对应 KV 头，输出投影沿输入轴生成同形 partial。Q/K 归一化保留单头宽度，
RoPE/MRoPE 同步绑定本地 head 数，未切片的表和控制张量保留源形状。四个状态端口沿头轴
同时缩窄，并保留各自的 batch 和序列维。临时输出 sidecar 的每个切片与共享张量都按各自
新偏移绑定原有材料。在 Tiger 原地核对正式图全部 16 个全注意力层的默认域归一化、FP32
MRoPE 包装、头数及固定形状常量。V2 源程序以 `localStateSlots` 绑定每个 CALL 的 past 端口，
同一入口声明对应的 present successor。Selection、冷装配和缓存重开对照签封的生成合同，
同时验证端口所有权、配对和顺序。`NativeCanonicalRolePreparer` 验证原始边界，ONNX 装配按
同一入口导出 rank 的物理状态形状。`RegistryNativeModelRunnerFactory` 把状态对交给现有
`NativeEntryRunner`，由入口自己的 ONNX Session 保存和恢复。归约只消费声明的 partial。
分片候选仍需从真实图派生这些 CALL，并通过线性注意力与两类布局的整模型验证。

**算子普查决定了可行路径**（同一次 GraphProto 解析，
[`evidence/spec235-27b-op-census.json`](../../evidence/spec235-27b-op-census.json)）：全图 1,813 个节点里，
通用两 rank 布局的算子白名单（`deriveNativeOnnxTwoRankLayouts` 的 Conv/MatMul/Softmax + 固定集合）
**不接纳 498 个节点**：

| 算子 | 数量 | 含义 |
| --- | ---: | --- |
| `SkipSimplifiedLayerNormalization` | 128 | 融合残差归一化（每层 2 个 × 64 层） |
| `LpNormalization` | 96 | 线性注意力 q/k L2 归一化（48 层 × 2） |
| `CausalConvWithState` | 48 | 线性注意力因果卷积（带 `past.*.conv` 状态） |
| `LinearAttentionGate` / `LinearAttention` | 48 / 48 | 线性注意力核心（带 `past.*.recurrent` 状态） |
| `GatedRMSNorm` | 48 | 线性注意力输出门控归一化 |
| `SimplifiedLayerNormalization` | 33 | 其余归一化、最终 norm |
| `MRotaryEmbedding` | 32 | 3 轴 MRoPE（32 个位置嵌入节点） |
| `GroupQueryAttention` | 16 | 16 个全注意力层（KV 状态端口挂在它上面） |
| `ReduceSum` | 1 | 掩码预处理 |

通用两 rank 逐算子布局当前缺少这些算子的规则。D5 使用已验证的语义区域组织 rank-local CALL，
在行分片投影之后经已签封 SUM 汇合，再运行消费完整隐状态的算子。全注意力和线性注意力的
融合节点按各自物理端口和常量改写。跨 rank 共享的控制张量按真实依赖发布。

NativeOnnxSourceEntryProgramV1 写两元素 operator-layout 坐标。当前解析器接受 DSH
过渡版本写入的三元素坐标并规范化为两元素。消费者按查验过的形状恢复 extent。
此兼容范围限于坐标编码。

**可切投影的完整清单已导出**（`evidence/spec235-27b-shard-plan.json`，按投影名聚合、去重后每组
只有一个形状）：`q_proj[5120,12288]`、`k_proj`/`v_proj[5120,1024]`、`o_proj`/`out_proj[6144,5120]`、
`qkv_proj[5120,10240]`、`z_proj[5120,6144]`、`a_proj`/`b_proj[5120,48]`、
`gate_proj`/`up_proj[5120,17408]`、`down_proj[17408,5120]`，全部 float16。该文件即实现时的
切分输入：N 轴（输出通道）按 head/FFN 通道切，K 轴（归约通道）产同形 partial。

CPU 作业 `314945` 已用实际 27B 图和权重生成纯 TP 与 Hybrid 的布局计划，分别核对了每个角色的
权重预算和状态端口。运行时动态边界沿已签封的端口合同核验。跨段张量的实际传输和计量仍须从正式
运行取证。静态布局结果及受限验证见 [T007](tasks.md#t007)。

<a id="d5-acceptance"></a>

### 设计关闭与独立判据

编码第一步用冻结图的原生输入/metadata 确认 64 层分区和权重范围。先选一个可独立验证的
全注意力区域及一个线性注意力区域，核对 exporter 到 ONNX、prepare 到 restore、两个 rank 到
未切分计算的映射。记录实际 FP16/累加类型、归约顺序、共享控制端口及每个状态的具体轴。
对每层验证完整、无重叠分片与份额，逐轮检查 KV、卷积和递归的状态跨度及归属。
数值判据由独立未切分参考与现有 FP16 误差合同冻结；各类状态若缺参考或未冻结接受准则，
保持对应范围 DRAFT。不能用四则运算推测的形状、通过小图或减少输出长度替代真实图核对。

Tiger 样本按 [P4](plan.md#p4--27b-fp16-tp-与-hybrid-交付顺序) 调度和停止。记录匹配资源的
双节点 PP 与 TP 对照，以及同候选三节点 Hybrid 的实际拓扑和冷暖各轮。各 run 都用 D3 的独立参考，严格比较
两轮 32/32 token、前缀 64/128、真实状态复用、认证 checkpoint、实际 CUDA 及非强制清理。
状态端口/谱系验证和内部状态数值覆盖独立列示。输出按 P3 登记逻辑、编码、线上字节、
分方向 partial 和 SUM、PP 激活、重传、TTFT、解码及资源峰值。历史 PP 和拒绝继续绑定各自的旧候选。
更换候选时按 P4 重验受影响边界。
