# T01 · ORT 1.26 CPU BF16 外部物料探针

日期：2026-12-04。探针使用本机 C++ ORT `/opt/onnxruntime-1.26.0`，不是 Python
`onnxruntime` 包。目标只回答一个前置问题：Qwen4 的 BF16 外置 initializer 能否在没有
全模型 Cast 的情况下被 CPU 读取并按行 Gather。

## 探针 A：BF16 initializer + Cast + MatMul

- ONNX opset 17，initializer `W_bf16` 为 `[4,2]` BF16，`Cast` 到 FLOAT 后与
  `[1,4]` 输入做 `MatMul`。
- 结果：`y = [50,60]`，形状 `[1,2]`，与手算一致。
- 结论：ORT CPU 可读取 BF16 initializer，`Cast` 和后续 FLOAT MatMul 正常。

## 探针 B：外部数据 BF16 Gather + Cast

- `W_bf16` 为 `[2,4]`，保存到 `bf16_probe.data` 外部文件；模型
  `Gather(axis=0, indices=[1])` 后 `Cast` 为 FLOAT。
- 结果：`[5,6,7,8]`，形状 `[1,4]`，证明 external data 的 BF16 行读取和 Cast 可用。

## 探针 C：BF16 MatMul 直接执行

- 输入和 initializer 都是 BF16，op 为 `MatMul`。
- 结果：`Could not find an implementation for MatMul(13) node`。
- 结论：ORT CPU 没有 BF16 MatMul kernel；Qwen4 的专家/投影计算必须按选中行
  `Gather` 后 `Cast` 到 FLOAT，或由已声明的 C++ CPU 自定义算子承担。不能把整表
  initializer Cast 成 FP32（会突破 200 GB 预算）。

## T01 影响

1. `OnnxRuntimeModelRunner` 的 Qwen4 entry 必须把 BF16 外置权重保留到
   `Gather`/专家选择边界，之后才 Cast；图级全 Cast 不可接受。
2. 这也给出 T01 的首个失败边界：若某个 entry 出现 BF16 MatMul，应停在 session
   初始化/首算子，而不是改用另一 backend。
3. 仍需用同一 ORT 1.26 C++ 接口验证 Qwen4 的 QSA、Gated DeltaNet 自定义算子、
   Qwen4 PLE 的 128 shard 合并和外部文件数限制；本探针不覆盖这些。

相同断言已移入维护中的 native test target：
`tests/unit-tests/onnx-source.t.cpp::ExternalBf16RowsRequireCastBeforeCpuMatMul`，
由 `build/onnx-source --run_test='*/ExternalBf16RowsRequireCastBeforeCpuMatMul'` 覆盖。
临时探针模型不提交为产品输入。

## 资产准备状态（2026-12-04 02:45）

- 本机缓存目录：`/home/tma1/.cache/ndnsf/qwen4-35b-a3b/source`
- 已取得 config、README、tokenizer 说明等小文件，约 320 MB 后下载停滞。
- 对 HF LFS 的 range 测试约 **1 MB/s**；33 个 safetensors 共 113,646,523,896 B，
  按该速率约 30 小时，不能作为本轮可完成的 T01 物料步骤。
- `torch` CPU 工具链的下载同样停滞；本机没有可用的 Qwen4 ONNX 导出环境。
- 已停止后台下载进程，未把不完整缓存标记为 READY。T01 仍缺 Qwen4 权重和导出工具链。

## PLE n-gram 索引实现（2026-12-04）

已新增 `NDNSF-DistributedInference/cpp/adapters/qwen/qwen4-ple.{hpp,cpp}` 的
`qwen4PleNgramIds`：按冻结配置的 `ngram_size=3`、`heads_per_ngram=8`、层 1 的
layer multipliers、prime 词表大小和 EOS 分段规则生成每 token 16 个表行索引。

native test：

`tests/unit-tests/onnx-source.t.cpp::Qwen4PleNgramIdsMatchFrozenLayerOneFacts`

覆盖 3 个 token 的 48 个索引、非法 `ngram_size` 和空输入；测试通过。该实现尚未与
PLE gather/卷积、ONNX entry 或真实 40.96 GB 表连接；这些仍属于 T01 剩余工作。

## PLE BF16 行 gather（2026-12-04）

`qwen4PleGatherBf16` 已加入同一实现：接受 BF16 表 `[rows, columns]` 和 n-gram
索引，返回行主序 BF16 行；越界索引、空表、空输入和无效列数均在入口拒绝。
native test 同时覆盖正常 gather（3 行 × 4 列）和非法行/空表；测试通过。
尚未与真实 128 个 PLE shard 的表偏移、key/value 投影和 dilation 卷积连接。

## PLE 128 shard 布局核对（2026-12-04）

通过 HF `safetensors` 头读取 PLE 的 128 个 shard 元数据：

- 每个 shard：`[1250028, 128]` BF16，320,007,168 B；
- 128 个 shard 合计 40,960,917,504 B，与 plan 的 PLE 预算一致；
- 全局 id → shard/id 映射为 `shard = id / 1250028`、`row = id % 1250028`。

`qwen4PleLocateRow` 已实现并加入 native test：0、边界、最后一行和越界都被覆盖；
测试通过。真实 PLE 表仍不在本机，表偏移/投影/卷积仍待连接。

## PLE 短卷积（2026-12-04）

`qwen4PleShortConv` 已实现：kernel 4、dilation 3、groups=channels、SiLU，
状态长度 9，输出按 token-major。Native test 用一个 1 通道/2 token 的精确例子验证
输出 `[0.0322262447, 0.0664011717]` 和状态 `[0,...,1,2]`，并拒绝输入大小不符；
测试通过。尚未接入 key/value/norm 投影、真实权重或 ONNX custom op。

## PLE grouped RMSNorm 与 key/query gated value（2026-12-04）

新增 `qwen4PleRmsNorm`（groups×group_size、F32 权重）和
`qwen4PleGateValue`（key/query 点积除以 sqrt(hidden)、sign-sqrt、sigmoid、
按 stream 乘 value）。Native test 使用 1 token/1 group/2 hidden 的精确值：

- RMSNorm：`[0.84852814, 1.13137085]`；
- gated value：`[9.85291067, 9.85291067]`；
- 尺寸不符被拒绝。

测试通过。尚未接入真实投影权重和 PLE 表。

## PLE F32 linear（2026-12-04）

新增 `qwen4PleLinear`（row-major F32 权重 `[out, in]`），用于 PLE key/value
投影的测试替身。Native test 验证 2×2 恒等投影和尺寸拒绝；测试通过。真实投影权重
仍来自 Qwen4 checkpoint，尚未接入。

## PLE 层组合（2026-12-04）

新增 `qwen4PleLayer`：把 n-gram id、BF16 表 gather、key/value linear、grouped
RMSNorm、key/query gate、short conv 和残差组合为 `[tokens, streams, hidden]` 输出，
并返回下一卷积状态。Native test 使用 1 token/1 stream/1 hidden、单行 BF16 表和
全 1 权重，得到 `11.6969366` 与状态 `[0,...,0,1]`；测试通过。真实投影权重/PLE 表
尚未接入。

## 四流 hyper-connection mixer（2026-12-04）

新增 `qwen4HcMix`：grouped RMSNorm → /streams + SiLU down → sigmoid up →
按 stream 加权平均，可选 `2*sigmoid(block/streams)` injection。Native test 用
1 token/1 stream/1 hidden 全 1 权重验证 `mixed=0.6750375274`、
`injection=1.4621171573`，并验证 no-injection 路径；测试通过。真实 hc 权重
尚未接入。

## Qwen4 MoE router（2026-12-04）

新增 `qwen4MoeRoute`：F32 router logits 上做 softmax，按概率取 top-k，
在选中集合内归一化，返回 expert indices/weights。Native test 用 2 experts
验证 top-1、top-2 归一化和尺寸拒绝；测试通过。实际 256-expert 权重、专家
partial 和 SUM 尚未接入。

## MoE 专家 partial（2026-12-04）

新增 `qwen4MoePartial`：按路由 top-k 选专家，读取 gate/up 合并权重和 down
权重，对 `[lo,hi)` 的 intermediate 通道计算
`down[:,lo:hi] · (SiLU(gate)·up)`，乘 routing weight 后累加到 `[tokens,hidden]`。
Native test 用 1 expert/2 hidden/2 intermediate 验证 `[0.7310586,0.7310586]`
和空范围拒绝；测试通过。TP rank 的 256 通道分片、真实 256 experts 和 SUM 仍待接入。

## TP 通道范围与 partial SUM（2026-12-04）

新增 `qwen4MoeChannelRange`（512 intermediate 均分给 rank）和
`qwen4MoeSum`（按 rank 顺序逐元素相加，固定元素数）。Native test 验证
rank0 `[0,256)`、rank1 `[256,512)`、越界 rank 拒绝，以及 `{1,2,3}+{4,5,6}`
得到 `{5,7,9}` 和 shape 拒绝；测试通过。真实 TP SUM 的 NDN 依赖/序号检查
仍待接入。

## Gated DeltaNet 单 token 步（2026-12-04）

新增 `qwen4GatedDeltaStep`：Q/K L2 norm、Q 再除 sqrt(head_dim)、按 value head
分组、decay、delta-rule 状态更新和输出读取。Native test 用 1 key head/2 value
heads、2×2 状态验证输出 `1.4142135624` 和状态 `2.0`；尺寸错误拒绝。测试通过。
chunked prefill、conv1d、A_log/dt_bias 和真实权重仍未接入。

## Gated DeltaNet causal conv（2026-12-04）

新增 `qwen4GatedDeltaConv`：kernel 4、state 3、groups=channels、SiLU。
Native test 用 1 channel/2 tokens 验证输出 `[0.0322262447,0.1405441252]` 和
状态 `[0,1,2]`；测试通过。真实 qkv projection、conv 权重和 chunked prefill
仍未接入。

## RMSNorm 权重语义修正（2026-12-04）

对照 `Qwen4MoeTextRMSNorm.forward`，P求 norm 的 checkpoint 权重是零中心增量，
计算应为 `x * rsqrt(mean(x^2)+eps) * (1+weight)`，不是直接乘 `weight`。
`qwen4PleRmsNorm` 已修正；native test 用 weight=0 保持原期望，并新增 weight=1
的 `1.6970562748` 断言。该修正同样影响 HC/PLE 层的 1+weight 语义。

## RMSNormGated（2026-12-04）

新增 `qwen4RmsNormGated`：按 head_dim 做 RMSNorm，乘 checkpoint weight，
再乘 `output_gate_type` 激活；当前 Qwen4 config 为 sigmoid。Native test 用 `[3,4]`、全 1 gate/weight 验证
`[0.6203237770,0.8270984293]` 和尺寸拒绝；测试通过。该语义为
`Qwen4MoeTextRMSNormGated` 的 weight（ones），与 PLE 的零中心 `1+weight` 不同。

## Gated DeltaNet 完整 decode block（2026-12-04）

新增 `qwen4GatedDeltaDecode`：in_qkv/in_z/in_b/in_a projection、causal conv、
Q/K/V split、beta/g（A_log/dt_bias + softplus）、单 token delta rule、
RMSNormGated、out projection。Native test 用 1 key/1 value head、2×2 状态和
构造权重得到 `[1.03387022,0]`（理论 1.0338729568，浮点差约 2.7e-6）；
测试通过。真实权重、chunked prefill 和完整 layer 组合仍待接入。

## Qwen4 shared expert（2026-12-04）

新增 `qwen4MoeShared`：shared gate/up/down MLP、SiLU、独立 sigmoid gate；
Native test 用 1 hidden/1 intermediate 全 1 权重得到 `0.3655292893`，
并验证 gate 长度拒绝。测试通过。真实 shared 权重与 routed 输出合并仍待接入。

## QSA block selection（2026-12-04）

新增 `qwen4QsaSelect`：按 `compress_ratio=4` 对 key 做 block mean pooling，
relu 点积/√head_dim 打分，选 top block 的 token 加尾部未满块，返回升序 token
索引。Native test 用 2D query/8 keys 验证选择 `[0,1,2,3]` 和非法 blockSize；
测试通过。Indexer 的 layernorm/RoPE、4 query heads 和真实 attention mask 仍待接入。

## M-RoPE（2026-12-04）

新增 `qwen4MropeFrequencies`/`qwen4ApplyMrope`：partial rotary 64/256、
sections 11/11/10、三维 text/height/width 重排、rotate-half。Native test 用
position (1,2,3)、全 1 head 验证 `[-0.30116868, 1.38177329, …, 1]` 和非法
headDim 拒绝；测试通过。QSA attention 的 mask/cache 仍未接入。

## Qwen4 full-attention decode step（2026-12-04）

新增 `qwen4AttentionStep`：q_proj 的 query/gate 切分、K/V projection、
Q/K per-head RMSNorm（1+weight）、M-RoPE、GQA repeat、causal/selected mask、
softmax、sigmoid gate、o_proj，并维护 K/V cache。Native test 用 1 head/2D
identity 权重验证输出 `[0.5,0]`；测试通过。QSA selected mask 的 cache/tail
和真实权重仍待接入。

## HC expand（2026-12-04）

新增 `qwen4HcExpand`：把单个 sublayer 的 `[tokens,hidden]` 输出按每个 stream 的
injection 加回 `[tokens,streams,hidden]` 残差。Native test 验证
`hyper {1,2,3,2}` + `sublayer {10,10}×0.5` 得到 `{6,7,8,7}` 和尺寸拒绝；
测试通过。C++ toy layer 仍待组合。

## MoE block 合并（2026-12-04）

新增 `qwen4MoeBlock`：按 rank 顺序求和 routed partial，再与 shared expert
逐元素相加；Native test 验证 `{1,2}+{3,4}+shared{5,6} = {9,12}` 和 shape
拒绝；测试通过。真实 routed/shared 权重和 NDN 依赖仍待接入。

## QSA projection（2026-12-04）

新增 `qwen4QsaProject`：index qk projection、per-head RMSNorm（1+weight）、
M-RoPE，输出 query/key。Native test 用 1 query/1 KV head、2D 构造权重验证
`query[0]=key[0]=1.41421211`（head RMS 的 √2），测试通过。真实 QSA 权重、
cache/tail mask 仍未接入。

## MoE forward（2026-12-04）

新增 `qwen4MoeForward`：router → routed partial `[lo,hi)` → shared expert →
block 合并。Native test 用 2 experts/top1、零权重验证 2 hidden 输出为零；
测试通过。真实权重仍待接入。

## Qwen4 custom ONNX op library（2026-12-04）

新增 `ndnsf-qwen4-custom-ops`（domain `ndnsf.qwen4`）：

- `PleNgram`：int64 ids + 8-int config → int64 `[T,16]` ngram ids；
- `PleGather`：int64 ids + BF16 table → BF16 `[T,columns]` rows。

用 ORT 1.26 CPU `RegisterCustomOpsLibrary` 直接建图验证：

- `PleNgram` 输出首值 `8241`、末值 `151350`，与 native 样例一致；
- `PleGather` ids `{2,0,1}` 得到 BF16 行 `40a0 40c0 / 3f80 4000 / 4040 4080`。

该库目前只覆盖这两个 op；还缺 GDN/QSA/attention/HC/PLE 复合 op 的 ONNX 化。

## PleLayer custom op（2026-12-04）

`ndnsf.qwen4::PleLayer` 已实现并加入 `ndnsf-qwen4-custom-ops`：11 个输入
（hidden/ids/table/6 组 PLE 权重/convState/config），两个输出（PLE 输出/N 状态）。
用 ORT 1.26 CPU 的 toy 1 token/1 stream/1 hidden 图实际运行，得到
`y=11.6969`、`state[8]=1`，与 native test 一致；测试通过。该 op 尚未接入
DI `ONNX_SOURCE` catalog 和角色计划。

## HcMix custom op（2026-12-04）

`ndnsf.qwen4::HcMix` 已加入 custom-op 库：hidden/norm/down/up/block/injection/config
输入，mixed/injection 两输出。ORT 1.26 CPU toy 图得到
`mixed=0.675037`、`injection=1.46212`，与 native test 一致。尚未接入 DI catalog。

## MoeForward custom op（2026-12-04）

`ndnsf.qwen4::MoeForward` 已加入 custom-op 库：hidden/router/gateUp/down/shared
四权重/config，输出 `[tokens,hidden]`。ORT 零权重 toy 图（1×2、2 experts/top1）
得到 `[0,0]`，与 native MoE forward 一致。尚未接入 DI catalog。

## GatedDelta custom op（2026-12-04）

`ndnsf.qwen4::GatedDelta` 已加入 custom-op 库：13 输入（hidden/9 组权重/
convState/recurrent/config），3 输出（output/convState/recurrent）。ORT 1.26 CPU
toy 图验证输出 `[1.03387,0]`，与 native decode 一致。尚未接入 DI catalog。

## HcExpand custom op（2026-12-04）

`ndnsf.qwen4::HcExpand` 已加入库：hyper/sublayer/injection/config → expanded
hidden。ORT toy 图得到 `{6,7,8,7}`，与 native test 一致。

## Attention custom op（2026-12-04）

`ndnsf.qwen4::Attention` 已加入库：hidden、四组投影、q/k norm、cos/sin、
K/V cache、selected indices、config；输出 attention、更新后的 K/V。ORT toy 图
（1 head/2D，identity 权重）得到 `[0.5,0]`，与 native attention 一致。

## QsaSelect custom op（2026-12-04）

`ndnsf.qwen4::QsaSelect` 已加入库：query/rawKeys/config → 选中 token 索引。
ORT 1.26 CPU toy 图（1 head/2D、8 keys、block 4、top1）得到 `[0,1,2,3]`，
与 native QSA selection 一致。

## QsaProject custom op（2026-12-04）

`ndnsf.qwen4::QsaProject` 已加入库：hidden/qkWeight/qNorm/kNorm/cos/sin/config
→ query/key。ORT toy 图得到 `query[0]=key[0]=1.41421`，与 native QSA projection
一致。

## 40 层结构同构 toy 图（2026-12-04）

新增生成器 `tests/fixtures/spec275/generate-qwen4-toy40.py`：40 层、10 full +
30 linear、PLE 第 1 层、四流 HC、256 experts/top8、cut20 可切、TP 16→8+8 的
零构造权重 toy 图，共 244 节点、48 initializers。用 ORT 1.26 CPU custom-op
库实际执行，输出 `[0.5,0.5]`（零权重 HC gate 的默认 sigmoid 0.5），图完整跑通。
这不是独立数值参考，也没有独立参考/两轮会话；下一步需要给 toy 注入可区分权重
和参考，并切 PP2/TP2。

## PP2 cut20 toy handoff（2026-12-04）

生成器支持 `START END` 参数。分别生成 layers 0–19 和 20–39 两张 toy 图：

- PP0 输出 hcut `[1,4,64]`；
- PP1 以该 hcut 为输入，输出 final `0.5`；
- 与完整 40 层 toy 图输出一致（零权重下 HC gate 默认值）。

这是结构/接口连通性证据，不是独立数值参考；尚未接入 NDNSF DI 的角色计划和
MiniNDN。

## MoePartial / MoeShared custom op（2026-12-04）

新增 `MoePartial`（router/routed partial 的 `[lo,hi)`）和 `MoeShared`（shared
expert）两个 custom op。ORT 1.26 CPU 零权重 MoePartial toy 图输出 `0`；两者
尚未组合成 TP 双 rank 图。

## MoeShared ORT 验证（2026-12-04）

`ndnsf.qwen4::MoeShared` 已用 ORT 1.26 CPU 零权重 toy 图验证，输出 `0`。
MoePartial/MoeShared 均已实际可调用；TP 双 rank 图仍待组合。

## TP2 routed partial 等价性（2026-12-04）

Native test 用 1 token/2 hidden/2 intermediate、expert0 的构造 gate/up/down：

- 单 rank full MoE `[lo,hi)=[0,2)`；
- rank0 `[0,1)` + rank1 `[1,2)`；
- `qwen4MoeSum` 结果与 full 在 0.0001% 内一致。

这是 TP MoE 数学的 native 等价性证据；尚未进入 ONNX 双 rank 图或 NDN。

## TP2 toy 单层 partial/SUM（2026-12-04）

新增 `tests/fixtures/spec275/generate-qwen4-toy-tp.py`，生成 FULL、rank0、rank1、
post 四张 toy 图。rank0 输出 `[0,8)` partial + shared + h1/injection，rank1 输出
`[8,16)` partial；外部相加后由 post 图做 HcExpand。ORT 1.26 CPU 零权重图：
full=1、post=1，结构上证明了 TP partial/SUM 与 FULL 的接续路径。
仍不是独立数值参考，也没有 40 层 TP 双 rank 会话。

## 40 层 TP toy 双 rank 结构（2026-12-04）

`tests/fixtures/spec275/generate-qwen4-toy-tp40.py` 接受 layer index，按
`layer%4==3` 生成 Attention 层、其余生成 GatedDelta 层；每层生成 FULL、rank0、
rank1、post 四张图。C++ 循环 40 层：rank0/rank1 各自 partial，外部相加后
post HcExpand，与 FULL 图逐层一致。零权重 toy 最终 full=1、tp=1。

这仍是结构/接口证据：没有独立数值参考、没有真实 DI 角色计划/NDN 会话/两轮。

## 40 层随机非零权重 toy（2026-12-04）

新增 `generate-qwen4-toy40-random.py`：在保持 40 层结构和零/小随机权重
（seed 1234、±0.01）下生成完整 toy 图。ORT 1.26 CPU 运行完成，输出
`[0.503168,0.503168]`（有限、非零）。这不是独立参考；仍需固定权重/独立
参考对和多轮状态。

## 随机非零 PP/TP toy 等价（2026-12-04）

- PP：用同一 seed 的非零权重生成 layers 0–19/20–39；PP0 hcut=1.96383，
  PP1 final=0.503168，与完整 FULL 随机 toy 的 0.503168 一致。
- TP：生成每层 FULL/rank0/rank1/post 四图，rank0 `[0,8)` + rank1 `[8,16)`，
  外部 SUM 后 post；40 层循环得到 full=0.877258、tp=0.877258。
这不是独立参考（FULL 与 rank 图使用同一组 custom op 和相同 seed 权重），但证明
非零权重下 PP cut20 与 TP partial/SUM 的结构路径自洽。

## Qwen4 tiny PyTorch reference（2026-12-04）

在 Tiger 的独立 Python 3.11 环境（`torch 2.6.0+cpu`、`transformers 5.26.0.dev0`、
onnx/onnxruntime）上，用官方 config 缩小为 4 层、hidden 64、8 experts/top2、
vocab 256 的 Qwen4 模型，CPU 前向得到：

- 参数 2,751,820；
- logits `[1,3,256]`，全部有限。

注意：该 transformers 提交的 QSA indexer 有一个 `scatter` index dtype 问题，需要
`scatter_indices.long()`；这是参考环境补丁，不进入产品代码。该 tiny 模型可作为
toy 的独立参考，之后需要把同一权重与 custom-op 图对齐。

## Tiny Qwen4 ONNX 导出尝试（2026-12-04）

在 Tiger Python3.11/torch2.6/transformers 上尝试 `torch.onnx.export` tiny Qwen4：

- 首次失败：causal_conv1d 参考实现的 `padding` 在追踪时为 `[]`；
- 关闭 hub kernel 并固定 padding=3 后，继续失败在 QSA
  `selected_token_mask.scatter(...)` 的 symbolic export。

因此 tiny PyTorch 参考可运行，但**尚未导出为 ONNX**；QSA indexer 的
`scatter`/动态 mask 需要改为 ONNX 可表达的 `index_put` 或自定义 op。该问题与
T00 的 toy custom-op 图是同一类边界。另试了 `dynamo=True` 导出，仍在
`_select_tokens` 失败。

## Qwen4 全量源权重下载完成（2026-12-04）

- 33 个 `model-*.safetensors` 全部下载；
- 文件大小合计 113,646,722,552 B（文件头开销使总大小高于 tensor 元数据
  113,646,523,896 B）；
- `sha256sum -c` 对照 HF LFS oid：**33/33 OK**；
- 登录节点下载 + 正确数值顺序拼接；此前并行分片按字典序 `cat` 导致 31 个
  FAILED，已修正为 `seq 0..n-1` 后全部通过。

这是 T01 的模型源物料，尚不是 ONNX 工件。

## 全量 Qwen4 BF16 PyTorch 参考前向（2026-12-04）

在 Tiger `itiger01`（Slurm 316597，16 CPU、256 GB 申请）上加载完整 33 个
BF16 shard，CPU 前向 `input_ids=[1,2,3]`：

- logits shape `[1,3,248320]`；
- logits SHA-256：
  `sha256:bc42da5adb8c28f010930c95aa3180c8a5250c4a1945e203213e5e218278946f`；
- 前 8 个 logits：`[4.59375,6.3125,5.84375,1.5,1.65625,1.3671875,1.28125,4.65625]`；
- 进程峰值 RSS 约 **80.6 GB**。

这是全量模型的独立 PyTorch 参考，不是 ONNX/NDNSF 候选结果；可用于后续
T01/T02/T03 的参考侧，但尚未与 custom-op 图对齐。

## HcMix 独立 PyTorch 交叉验证（2026-12-04）

用 tiny Qwen4 的 `attn_hyper_connection` 权重和随机输入 `[2,4,64]`：

- PyTorch module 输出 `mixed`/`injection` 存为参考；
- 用同一组权重构造 `ndnsf.qwen4::HcMix` ONNX 图，在 ORT 1.26 CPU +
  `libndnsf-qwen4-custom-ops.so` 上执行；
- maxabs `mixed = 5.96e-8`，`injection = 1.19e-7`。

这是首个 **custom op 与独立 PyTorch 权重/输出** 的直接对齐，不再只是同一
实现的 PP/TP 自洽。下一步按同样方式覆盖 PLE/GDN/Attention/MoE。

## PLE 独立交叉验证（未通过，待查）

用 tiny Qwen4 的 PLE 权重和 `input_ids=[5,6]` 与 PyTorch `ple` 输出对齐：

- HcMix 已通过（maxabs ~1e-7）；
- PLE 的 `PleNgram` 生成 id 与 PyTorch 不一致：
  - 第二个 token 的 16 个 id 完全一致；
  - 第一个 token 的 id 最大差 8870；
- 因此 PLE 输出 maxabs 仍为 1.8e4，不能作为通过证据。

初步定位：差异集中在首 token 的上下文/段起始或 head 偏移；先保留该失败边界，
不调整容差、不把 PLE 标为通过。

## PLE ngram id 修复与输出残差（2026-12-04）

发现并修复 `qwen4PleNgramIds` 的取模语义：PyTorch 用 int64 溢出后的
`torch.remainder`（floor mod），原实现对 `uint64` 结果取模，首 token 的 id 会
偏。改为把乘加结果按 int64 位模式解释后做 floor remainder。

结果：

- `PleNgram` id 与 PyTorch `input_ids=[5,6]` **完全一致**（idmax=0）；
- PLE 最终输出仍与 PyTorch 差 maxabs `2.0e4`，说明还有第二个差异，不能标记
  PLE 通过；
- native `Qwen4PleNgramIdsMatchFrozenLayerOneFacts` 仍通过（现有 fixture 未覆盖
  该 signed-wrap 边界，需补 fixture）。

## PLE 交叉验证完成（2026-12-04）

继续定位后确认：

- `PleNgram` id 的 signed remainder 修复后与 PyTorch 完全一致；
- PLE 输出残差来自测试构造的 **BF16 table 编码**（`onnx.helper` 用 int 列表构造
  BF16 会写错位），不是 `PleLayer` 数学；
- 改用 raw little-endian BF16 后，`PleLayer` 输出与 PyTorch maxabs
  `1.284e-5`（BF16 舍入范围），`PleGather` 嵌入 maxabs `1.22e-4`。

因此 HcMix 与 PLE 两个组件已有独立 PyTorch 对齐；临时 `PleGatherF32` 调试 op
已移除。

## MoE 独立交叉验证（2026-12-04）

用 tiny Qwen4 `Qwen4MoeTextSparseMoeBlock` 的 router/gate_up/down/shared 权重和
`hidden=[2,64]`：

- PyTorch `mlp(hidden)` 输出参考；
- 同一组权重构造 `ndnsf.qwen4::MoeForward` ORT 图；
- maxabs = `4.66e-10`。

因此 HcMix/PLE/MoE 三个组件已与 PyTorch 独立对齐。

## GatedDelta 独立交叉验证（未通过）

用 tiny Qwen4 `Qwen4MoeTextGatedDeltaNet` 的权重、`hidden=[1,64]`、零 conv/recurrent
状态，对比 PyTorch 单 token 前向与 `ndnsf.qwen4::GatedDelta` ORT 图：

- maxabs = `2.39e-2`，未达到可接受范围；
- 输出 shape 声明也有差异（custom op 返回 `[64]`，图声明 `[1,64]`），先修正
  布局后再做数值判断；
- 保留失败边界，不把 GDN 标为通过。

当前独立对齐：HcMix、PLE、MoE 通过；GDN、Attention/QSA 未通过或未测。

## GatedDelta stage comparison（2026-12-04）

强制 PyTorch 走 recurrent decode 分支（`DynamicCache` 零 recurrent + conv state、
`has_previous_state=True`）后，捕获 `torch_recurrent_gated_delta_rule` 的
q/k/v/g/beta：

- 按当前 C++ 公式复算 core attention：与 PyTorch 的 `core_attn_out` 差
  `5.65e-4`（参考幅值 `3.50e-4`），recurrent state 差 `1.39e-3`；
- 说明差异不是 prefill 路径，公式/状态布局仍有问题；下一步需对比 conv、
  q/k 规范化、beta/g 和 state 更新。

## GatedDelta 中间层定位（2026-12-04）

临时 debug op 输出 qkv/conv/q/k/v/beta/g/core：

- qkv、conv、beta、alpha 与 PyTorch 差在 `1e-10` 内；
- 将 `qwen4GatedDeltaStep` 的 L2 norm eps 从 `1e-12` 改为 PyTorch 的
  `1e-6` 后，core attention 差从 `1.6e-4` 降到 `1.16e-10`；
- 但 GatedDelta **最终输出**仍差 `2.37e-2`，说明残差在 `normGated` 或
  `out_proj` 一侧，尚未定位。

已修复 `qwen4-delta.cpp` 的 eps，并移除临时 debug op；GDN 仍不标记通过。

## GatedDelta 通过（2026-12-04）

第二处残差定位到 `output_gate_type`：Qwen4 config 为 `sigmoid`，而
`qwen4RmsNormGated` 原实现使用 SiLU。改为 sigmoid 后，用 tiny Qwen4 的
`Qwen4MoeTextGatedDeltaNet` 权重、单 token、零状态对比：

- maxabs = `4.66e-9`，通过。

native test 增加了一个 gate=2 的用例，区分 sigmoid（0.7473811/0.9965081）
与 SiLU，防止回归。

当前独立对齐：HcMix、PLE、MoE、GatedDelta 通过；Attention/QSA/DI 未完成。

## Attention 通过（2026-12-04）

残差定位到 `q_proj` 输出布局：PyTorch 先把投影 reshape 为
`[..., heads, 2*head_dim]` 再 `chunk(2)`，即 **每个 head 的 q 和 gate 交错**；
原实现误把前 `queryWidth` 当 q、后段当 gate。

改为按 head 拆分后，用 tiny Qwen4 `Qwen4MoeTextAttention` 权重、全选 mask、
空 cache、恒等 RoPE 对比：

- maxabs = `3.73e-9`，通过。

native Qwen4 用例重新构建并运行通过；Attention 布局问题仍需补一个 heads>1
的差异化回归用例。

## QsaSelectRope 独立验证（2026-12-04）

新增 `qwen4QsaSelectRope` / `QsaSelectRope`：按 block 池化 raw key，做
`k_layernorm` 的 `(1+weight)` 归一化，按 block 起点 cos/sin 旋转，score 后
选整块并拼 tail。

用 PyTorch tiny Qwen4 indexer 的 `_select_tokens` 对比：

- 8 tokens、block 4、top-1：ref=`[0,1,2,3]`，got 相同；
- 9 tokens（含 tail）、随机 cos/sin：ref=`[4,5,6,7,8]`，got 相同。

因此 QSA selection 的 block/pool/norm/rope/tail 路径已对齐；`QsaProject` 的 raw
key 归一化接口仍需按 PyTorch 分工调整。

## QsaProject raw-key 分工修正（2026-12-04）

PyTorch indexer 只对 query 做 q norm + RoPE；raw key 不 norm、不 RoPE，k norm 和
block 起点 RoPE 放到 selection。`qwen4QsaProject` 已改为只处理 query，raw key
直接输出；native 期望 key 从 1.4142 改为 1.0。`onnx-source` 重新构建并通过。

## 整层 Qwen4 GDN decoder 对比（2026-12-04）

用 tiny Qwen4 `Qwen4MoeTextDecoderLayer`（layer0，GDN + HC + MoE）的真实权重和
`hidden=[1,4,64]`，组装 custom-op 图：

`HcMix → GatedDelta → HcExpand → HcMix → MoeForward → HcExpand`

对比 PyTorch 整层输出：

- **maxabs = 3.49e-10**，通过。

这是首个“整层（HC+GDN+MoE）独立对齐”的结果，不再只是单 op 对比。

## 整层 full-attention decoder 对比（2026-12-04）

用 tiny Qwen4 layer3（full attention + HC + MoE）真实权重，indexer 在
PyTorch 侧临时置全选，组装 custom-op 图：

`HcMix → Attention → HcExpand → HcMix → MoeForward → HcExpand`

对比 PyTorch 整层输出：

- **maxabs = 1.19e-7**，通过。

结合 layer0 的 3.49e-10，两种 decoder 层（GDN 与 full attention）均已整层对齐。

## 4 层 toy 整栈独立对比（2026-12-04）

用 tiny Qwen4 的 4 层权重（layer0/1/2 GDN + layer1 PLE + layer3 full attention，
indexer 临时全选），按 `HcMix → GDN/Attention → HcExpand → HcMix → MoE →
HcExpand` 组装 custom-op 图；PLE 使用 `PleNgram`+`PleLayer`。

对比 PyTorch 逐层输出：

- **maxabs = 1.29e-5**（BF16 PLE table 范围），通过。

这覆盖了 4 层、两种 decoder 层型、PLE 和层间 hcut 接续，是 toy 整栈的首个独立
数值结果。

## 40 层 toy 整栈独立对比（2026-12-04）

同一 custom-op 图生成器扩到 **40 层**（30 GDN + 10 full attention、第 1 层 PLE、
四流 HC、8 experts/top2），使用 tiny Qwen4 40 层真实权重，indexer 临时全选。

对比 PyTorch 40 层逐层输出：

- **maxabs = 2.50e-5**，通过（BF16 PLE/舍入范围）。

40 层同构 toy 现在同时具备：结构跑通（ORT）和独立 PyTorch 数值参考。

## Toy ONNX 图身份（2026-12-04）

用维护的 `generate-qwen4-toy40.py` 重新生成 40 层图：

- 244 nodes、48 initializers；
- 3.4 MB；
- SHA-256 `sha256:5e03204569229ba590d34f7e4aa76c0766e5a689c273d51dc7b1f869079ef472`；
- 已写入 `tests/fixtures/spec275/qwen4-toy-manifest.json`。

这是后续 toy `ONNX_SOURCE` catalog 可引用的图身份；尚不是 catalog 或运行证据。

## Toy ONNX canonical 身份（2026-12-04）

用重建后的 `native-source-inspect --catalog` 检查 40 层 toy 图，得到：

- canonical graph digest：`sha256:6dd6db4bca2c596d560dd41b2d2ed56e7e3e065227f08f88e23ba10d197aced8`
- initializer digest：`sha256:c191ea3ef20087d2c7b7ae9f4b0107101eb7043f3cd3294672626173e32d2353`
- planning graph digest：`sha256:6c6ce8447c1092f226e33b8ef079ba2883c48f94b8ac519e4b5d8a2fae00cc9d`

已写入 toy manifest；这是 catalog 身份输入，不是 catalog 本身。

## Toy catalog 加载尝试（失败边界，2026-12-04）

在 `tests/unit-tests/di-native-planning.t.cpp` 临时加入 toy ONNX 的
`NativeRequestCatalog::load` 用例：

- 首次 `DI_NATIVE_ONNX_SOURCE_LIMIT`：`NativeAssemblyControl` 的 source 上限仍
  是 1 MiB，改为 8 MiB 后通过；
- 随后失败：`native canonical material initializer payload is invalid`。

因此 40 层 toy 图目前还不能直接作为 catalog source；需要检查空 tensor/BF16
initializer（attention 空 cache、PleLayer BF16 table）能否被 canonical material
接受。临时测试已回退，未把失败测试留在树中。

## Toy catalog initializer 失败边界更新（2026-12-04）

继续排除：

- 把空 cache initializer 改为 `[1,KVH*HD]` 后仍失败；
- 把 PLE table 从 BF16 改为 F32 后仍失败。

因此 `native canonical material initializer payload is invalid` 不是空 tensor 或
BF16 单独导致；临时改动已回退，仍需逐个 initializer 对比 canonical material
payload。

## Toy ONNX catalog FULL 加载通过（2026-12-04）

根因是 toy 生成器把大 F32 initializer 写成了 `float_data`；canonical material
的大张量 chunk 路径按 `raw_data` 处理，导致 payload 不匹配。改为 raw little-endian
F32 后：

- `NativeRequestCatalog::load` 成功加载 40 层 toy ONNX；
- FULL/`ONNX_SOURCE` 得到一个 `FullModel` 角色；
- 角色覆盖 **244 个节点**；
- 新图 SHA-256：
  `sha256:34828a66f92f7044787ba07127e99c9befaadfd3de991220bdadb2c6376f7661`。

对应测试：`di-native-planning.t.cpp` 的 `RequestCatalogLoadsLinearQwen4ToyFull`。
这说明 toy 的 FULL catalog 路径已打通；PP2/TP2 角色计划和 MiniNDN 仍未完成。

## Toy PP/TP catalog 角色限制（2026-12-04）

FULL catalog 已加载；继续尝试两角色计划：

- `selection_mode=component`：在 toy 图上选 boundary 后，角色规划报图张量键缺失
  （先 `h19c`，换节点后 `inj_0`）；
- `selection_mode=tensor_parallel`：报
  `unsupported two-rank ONNX operator: HcMix`。

因此现有 ONNX_SOURCE partition 不支持 toy 的自定义算子图（至少 HcMix），
PP2/TP2 需要标准算子图、或给 partition 增加自定义算子布局支持。临时测试已回退。

## Identity 边界仍无法 PP 切分（2026-12-04）

在 toy 图每层末尾加 Identity cut，选择 layer20 后的 Identity 作为 component
boundary；`NativeRequestCatalog::load` 仍报 `key 'h20c' not found`。

说明限制不是缺少边界节点，而是 partition 没有登记自定义算子输出张量（如
`h20c`），因此不能在自定义层之后切分。临时图/测试已回退。

## Toy PP2 component 计划通过（2026-12-04）

修复前一阶段缺少自定义算子输出张量的映射：

- 在每层末尾增加 Identity cut；
- 为 `h{layer}c` 与 `cut_{layer}` 声明 ONNX `value_info`；
- 选择 layer20 后的 Identity 作为 component boundary。

`NativeRequestCatalog::load` 的 `component` 模式现在成功返回两个角色
（Prefix/Suffix）；FULL 角色仍覆盖 284 节点（包含 40 个 cut Identity）。
新图 SHA：`sha256:b642e3a49577513399460cbab1d5a4c8ec7f6f22bb551d0ed924fb32a1a73091`。

TP2 的 `tensor_parallel` 仍报 `unsupported two-rank ONNX operator: HcMix`，尚未实现。

## Qwen4 toy catalog 文件加载通过（2026-12-04）

将 toy catalog 落为文件并通过 `NativeRequestCatalog::load`：

- 284 节点、`FullModel` 角色；
- 测试 `RequestCatalogLoadsQwen4ToyCatalogFile` 通过；
- 需要去掉 Qwen3 遗留的 state mapping/quantization 字段，模型 graph digest 使用
  planning digest `e41697fc…`，source canonical 使用 `283e033d…`。

该 catalog 使用 fixture adapter 身份，只证明结构/身份加载；不是生产 Qwen4 adapter 或
MiniNDN 部署证据。

## MiniNDN 两轮会话的 state 缺口（2026-12-04）

检查 toy catalog/graph 后确认：当前 40 层 toy 图是**无状态**图，没有显式
KV/recurrent/conv state 的输入输出；catalog 也没有 state mapping。

因此即使 catalog 能加载：

- 单次 FULL 前向可以表示；
- 但 MiniNDN 两轮会话无法正确接续（第二轮会从零状态重新开始），不能作为
  两轮 lineage 证据。

要完成 T00 的两轮请求，toy 图必须先暴露每层状态并接入 catalog/role state
mapping；这属于 graph/catalog 的新增工作，尚未实现。

## GatedDelta 两轮状态接续（2026-12-04）

用 tiny Qwen4 `Qwen4MoeTextGatedDeltaNet` 的 `DynamicCache` 连续两步：

- 第 1 步零 conv/recurrent 状态；
- 把 custom op 输出的 conv/recurrent state 喂给第 2 步。

对比 PyTorch：

- 第 1 步输出 maxabs `4.66e-9`；
- 第 2 步输出 maxabs `3.73e-9`；
- 最终 recurrent state maxabs `2.33e-10`。

说明 `GatedDelta` custom op 的 state 输入/输出可用于两轮接续；仍需把 40 层 toy
图的各层状态暴露给 catalog/NDN，才能做 MiniNDN 两轮。

## Attention 两轮 KV 状态接续（2026-12-04）

用 tiny Qwen4 layer3 attention（indexer 全选）、DynamicCache 连续两步：

- 第 1 步空 KV cache，selected=[0]；
- 第 2 步使用 custom op 输出的 keys/values，selected=[0,1]。

对比 PyTorch：

- 第 1 步输出 maxabs `3.73e-9`；
- 第 2 步输出 maxabs `2.10e-9`。

Attention 的 KV cache 输入/输出可用于两轮接续。仍需把 40 层 toy 图的全部
GDN/Attention/PLE 状态暴露给 catalog 和 NDN。

## PLE 两轮状态缺口（2026-12-04）

检查 PLE 的两步路径后发现两个缺失的状态：

- `PleLayer` 的 conv state 已作为 op 输出，可以显式接续；
- 但 `PleNgram` 的 n-gram 历史/前一轮 token context 没有作为图输入暴露；当前
  调用每次从 EOS 前导重新开始，第二步的 n-gram id 会与 PyTorch 的 cache 历史不一致。

因此 PLE 的两轮接续不能只靠 conv state；需要把 n-gram context（或等价 token
window）暴露为图输入/state，并更新 catalog state mapping。该实现尚未完成。

## PLE n-gram context 两轮验证（2026-12-04）

新增 `qwen4PleNgramIdsWithContext` / `PleNgramContext`，把前一轮 token window 作为
显式输入，而不是每次从 EOS 重开。

tiny Qwen4 PLE + DynamicCache 两步：

- 第 1 步 context `[EOS,EOS]`、id `[5]`：custom op 与 PyTorch ids 完全一致；
- 第 2 步 context `[EOS,5]`、id `[6]`：同样完全一致。

因此 PLE 的 n-gram context 可以做成显式 state；还需把它和 conv state 一起接入
40 层 toy 图和 catalog state mapping。

## 4 层 stateful toy 两轮对比（2026-12-04）

把 4 层 toy 图的所有 GDN conv/recurrent、Attention KV、PLE conv 和 n-gram context
暴露为图输入/输出，用 zero 初始状态跑第 1 步，再用第 1 步输出跑第 2 步：

- 第 1 步 hidden maxabs `1.29e-5`；
- 第 2 步 hidden maxabs `1.09e-5`；
- selected token 按步从 `[0,0]` 更新为 `[0,1]`。

这是完整的 4 层 toy 两轮状态接续证据（含 PLE context/conv 和 Attention KV）。仍需
把同一机制扩到 40 层并写入 catalog/MiniNDN。

## 40 层 stateful toy 两轮对比（2026-12-04）

把 40 层 toy 图（30 GDN + 10 full、PLE、HC、MoE）的全部 GDN conv/recurrent、
Attention KV、PLE conv 和 n-gram context 暴露为图输入/输出：

- 第 1 步 padding 前 hidden maxabs `2.50e-5`；
- 第 2 步 hidden maxabs `1.43e-5`；
- 第 2 步 selected token 从 `[0,0]` 更新为 `[0,1]`，并接续第 1 步全部状态。

这是 40 层 toy 两轮状态接续的独立 PyTorch 对比；下一步是把同一状态签名写入
catalog/role state mapping，并用于 MiniNDN。

## Stateful generator 可复现运行（2026-12-04）

用仓库内生成器重新生成 40 层 stateful 图并执行两步：

```
generate-qwen4-stateful-stack.py <config.json> stateful.onnx <libndnsf-qwen4-custom-ops.so>
```

结果与之前一致：step1 `2.503e-5`，step2 `1.432e-5`。说明该验证不依赖临时脚本。

## ONNX_SOURCE state binding 限制（2026-12-04）

通过临时 stderr 定位：`bindCatalogStateContracts` 对 ONNX_SOURCE 使用
DECLARED binding；此时 `declared` 来自候选的 `roleStateInputsByRole`，FULL/ONNX_SOURCE
候选没有该状态，declared=0，而 catalog 提供了 1 个 role 的 state mapping，直接报
`incomplete role cover`。

结论：ONNX_SOURCE 不能仅靠 catalog `state_inputs` 附加状态；必须先让 splitter/候选
从图或 catalog 构造 `roleStateInputsByRole/roleStateOutputsByRole`，或让
ONNX_SOURCE 支持 SOURCE binding。这是新的 DI 接口工作，尚未实现。

## ONNX_SOURCE SOURCE binding 尝试失败（2026-12-04）

尝试把带 `state_inputs` 的 ONNX_SOURCE catalog 视为 source-defined 状态绑定：

- 修改后 `split candidate role cover is incomplete`，因为 source-defined 路径会走
  Qwen/Llama 的 fragment/artifact role 覆盖假设，而 ONNX_SOURCE 候选不是该结构；
- 该修改已回退，不能通过简单改绑定标志解决。

因此 stateful ONNX_SOURCE 需要专门的 state 契约推导/角色映射实现。

## ONNX_SOURCE state contract 加载通过（2026-12-04）

在 catalog load 中为 ONNX_SOURCE 增加一步：当 catalog 声明
`state_inputs/state_outputs` 时，用映射里的图张量名从 inspected graph 生成
`roleStateInputsByRole/roleStateOutputsByRole`，再走 DECLARED 绑定。

结果：

- 4 层 stateful toy（含 GDN/Attention/PLE 状态）catalog 成功加载；
- 测试 `RequestCatalogLoadsQwen4StatefulContracts` 通过；
- fixture：7.3 MB stateful 图 + catalog。

该改动让 catalog state mapping 对 ONNX_SOURCE 生效；40 层 stateful catalog 仍需用
同一机制验证，MiniNDN 尚未部署。

## 40 层 stateful catalog 加载（2026-12-04）

用 40 层 stateful 图（49 MB，临时）与从 4 层 catalog 派生的 state mapping：

- `NativeRequestCatalog::load` 成功；
- 说明新的 ONNX_SOURCE state contract 推导对 40 层状态签名同样有效。

临时测试/49 MB 图未入库；4 层 stateful fixture 保留为可复现回归。

## MiniNDN profile 资产草案（2026-12-04）

为 4 层 stateful toy 生成：

- asset-recipe.json；
- generation-options.json（state 输入/输出名来自图）；
- local-profile-full-minindn.json（指向 stateful catalog/topology）。

未验证：`ndnsf-di cluster check` 不接受 local profile 字段；`validate` 因运行环境
state-root/OpenSSL 问题未执行。profile 标记 `DRAFT_NOT_RUNNABLE`，不是部署证据。

## Toy deployment definition 验证（2026-12-04）

用 `/tmp/qwen4lab` Python + `PYTHONPATH` 绕过系统 OpenSSL 导入问题，调用
`ndnsf_distributed_inference.ops.cli validate`：

- DeploymentDefinition（deploymentId/modelId/artifacts/roles）通过；
- 返回 digest：
  `sha256:93e5de420a27e53b534c18a94cfeb935c3478c1e117074de89d511a7a468557f`。

这是 **deployment definition 层**的验证，不是 `cluster check`、不是 MiniNDN 启动，
也不是两轮执行；catalog/graph 仍是 4 层 stateful fixture。


## 审计回应 AUD-9229a0a5（2026-12-04）

- D1（单 token custom op vs prefill T）：接受。GatedDelta/Attention kernel 当前只处理
  1 token；在所有层 R 前需补 T 循环并做 T=2 对照。
- D2（RMSNormGated 用 sigmoid 而非 SiLU）：**不同意**。tiny Qwen4 config 的
  `output_gate_type` 为 `sigmoid`，`Qwen4MoeTextRMSNormGated` 使用该激活；修复后用
  GDN 两步对比得到 4.66e-9/3.73e-9。已把 evidence 中旧 “SiLU” 描述改为
  “按 output_gate_type（当前 sigmoid）”。
- D3（copy 前未校验元素数）：接受，需加 count 校验与缺元素负例。
- D4（QSA RoPE 约定）：接受为待验证；需读 mrope 并与参考对照。
- D5（全掩码 softmax 除零）：接受，需显式报错。
- D7（external file 64 与 PLE 128 shard）：接受为制备前待解决。

## 设计修正：Qwen4 toy 用 EP2，不再要求 TP2（2026-12-04）

检查 DSV4.1F 路径后确认：

- `specs/272-deepseek-v41-flash-1017/evidence/scope-decision-ab.md` 明确 "EP：384 routed/
  top-6 的动态 all-to-all；TP 不是 MoE 的正确工具"；
- 但 Spec 272 同时声明角色内 TP/EP 不在该 Spec 实现；
- Spec 275 原文把 "256 routed experts" 的 MoE 扩展写成 TP2，并要求每层切
  routed expert 的 512-wide 中间通道；这与 DSV4.1F 的 EP 结论相反，也是
  `tensor_parallel` inspector 拒绝 `HcMix` 的根源。

已把 Spec 275 文档统一为 **EP2**：

- rank0 拥有 experts `[0,128)`，rank1 拥有 `[128,256)`；
- 同一 top-8 路由，各 rank 只计算本 rank 专家，未拥有专家的贡献为零；
- PLE/HC/attention/router 复制，shared expert 只加一次；
- 每层 `TENSOR_PARTIAL[T,2048]` + SUM；
- 不再要求 `tensor_parallel` ONNX 布局；旧的 `tensor_parallel` 被 V3 角色计划 +
  专家范围 partial 取代。

这不是放宽验收：SC-3 仍要求 40 层、两轮、FULL 同权重逐步匹配；只是把布局从
错误的 TP 改为与模型和 DSV4.1F 一致的 EP。实现层仍需新增 expert-range partial
（现有 `MoePartial` 是 intermediate channel 范围，不能直接当 EP 用）。

## EP2 expert-range partial 实现（2026-12-04）

新增 `qwen4MoeExpertPartial` / `ndnsf.qwen4::MoeExpertPartial`：

- 输入 hidden/router/gateUp/down，按 expert range `[e0,e1)` 只计算本 rank 专家；
- 不在范围内的 top-k 专家跳过，输出 `[T,hidden]` partial；
- native test 用 2 experts、expert0/expert1 两个 partial 求和，与 full routed MoE
  一致，测试通过。

这把 EP2 从文档设计落到可用算子；仍缺 EP2 role plan、SUM/rank 校验和 MiniNDN。

## GDN prefill T>1（2026-12-04）

`GatedDeltaKernel` 改为按 hidden 元素数推断 tokens，顺序执行单 token decode 并传递
conv/recurrent state；输出 `[T,hidden]`。

tiny Qwen4 GDN T=2 prefill 与 PyTorch 对比：

- maxabs `7.45e-9`，通过。

Attention 的 T>1 prefill 和逐 token M-RoPE 尚未改；D1 仅 GDN 部分完成。

## Attention prefill T>1（2026-12-04）

`AttentionKernel` 改为按 hidden 元素数推断 tokens，逐 token decode 并接续 KV state；
输出 `[T,hidden]`。

tiny Qwen4 layer3 attention、T=2 prefill、因果 mask、恒等 RoPE：

- PyTorch vs custom op maxabs `5.59e-9`，通过。

逐 token M-RoPE（每个位置不同 cos/sin）仍未在图输入中表达；当前测试用恒等 RoPE。

## prefill 逐 token M-RoPE（2026-12-04）

`AttentionKernel` 现在接受 `[T,head_dim]` 的 cos/sin，并在逐 token 循环中按 token
位置切片；T=1 仍接受 `[head_dim]`。

tiny Qwen4 T=2 prefill、随机逐 token cos/sin 对比 PyTorch：

- maxabs `5.59e-9`，通过。

## 审计回应 AUD-5df251cf（2026-12-04）

- D1（MoeExpertPartial/MoePartial 全量 F32 拷贝）：接受。当前 custom op 仍要求 F32
  initializer 并复制整组专家权重，与 BF16 外置权重和 200 GB 预算有冲突；需改为
  Gather 选中行后局部 Cast，并实测峰值。
- D2（partial/SUM 无 rank/edge/lineage）：接受。`qwen4MoeSum` 只校验元素数；EP2 身份
  校验尚未实现。
- D3（prefill 未闭合）：部分不同意。Attention 已在 `db6db83d` 支持 T>1，并在
  `9a4caae4` 支持逐 token M-RoPE；QSA indexer 仍只处理单 query，prefill 未完全闭合。
- D4（manifest 漂移）：接受并修正。`ple.table_rows=1024`、`indexer.head_dim=8`、
  `indexer.budget=16`，移除 `tp_split`；Python 守卫测试增加这三项和无 `tp_split` 断言。
- D5（shared expert 矛盾）：接受并修正 `contracts/ep2-qwen4-toy.md`：两 rank 复制计算，
  仅 rank0 在 SUM 后加一次。
- D6（T03 锚点/EP2 契约入口）：接受并修正。
- D7（旧 MoePartial 仍注册）：接受为风险；尚未加 deprecation/EP 拒绝。
- D8（config 哨兵不一致）：接受，尚未统一。
- 新增 copy element-count 校验（custom op），native 测试仍通过。

## EP2 SUM 身份校验（2026-12-04）

新增 `qwen4MoeSumChecked`：要求 partials=2、ranks 精确为 `{0,1}`、epoch/layer/edge
与期望一致，再按秩求和。

native test 覆盖：

- 合法 rank/epoch/layer/edge：与 full routed 一致；
- 重复 rank `{0,0}`：抛错；
- 错 epoch：抛错。

这补上了 SUM 的 rank/edge 校验入口；尚未接入 custom op/DI role plan。

## EP2 BF16 专家 partial（2026-12-04）

新增 `qwen4MoeExpertPartialBf16` / `MoeExpertPartialBf16`：

- gateUp/down 以 BF16 输入，按选中专家/通道逐值转 F32，不再整表复制为 F32；
- native test 用可精确表示的 0/1 权重，BF16 partial 求和与 full routed 一致。

这条证据证明 helper 可在计算中逐值转 FP32。`MoeExpertPartialBf16Kernel` 仍会先用
`copyBf` 复制 ORT 的全局 gate/up 与 down BF16 张量。新的 T00 将局部供数、生产归约和可运行
部署合入同一批。Shared expert 的最终语义见 [EP2 层内协议](../contracts/ep2-qwen4-toy.md#层内协议)。

## EP2 rank-local BF16 专家供数（2026-12-04）

新增 `qwen4MoeExpertPartialBf16Local` / `MoeExpertPartialBf16Local`：

- 每个 rank 只绑定本地 128 个专家的 gateUp/down；
- router 仍用全局 top-8；不在本 rank 全局范围的专家直接跳过；
- 不再复制整层 256 专家的 F32 权重；
- native test：两个 rank 各 1 个 local expert 的 partial 求和与 full routed 一致。

这把 D1 的“整表复制后过滤”改为“只读本地专家片段”。仍需 35B 峰值实测和 role plan 接入。

## QSA prefill mask 尝试（未通过长序列）

新增 `qwen4QsaSelectRopeMask` / `QsaSelectRopeMask`，并让 Attention 接受
`[T,T]` 选择 mask。

对比 PyTorch indexer：

- T=4、block4：mask 完全一致；
- T=16、block4、topk1：mask 有 32 个元素不一致，说明块池化/RoPE/选块语义仍有差异。

因此该实现不能作为 QSA prefill 通过证据；长序列选择仍需修正。

## QSA RoPE rotate-half 修正尝试（2026-12-04）

把 `qwen4QsaSelectRope` 的池化 key 旋转从相邻成对改为 rotate-half，T=4 mask 仍一致；
T=16 仍有差异（tail/selected block 行不一致），QSA prefill 仍未通过。

## QSA prefill mask T=16 通过（2026-12-04）

上次 T=16 的 32 个差异来自测试把随机 key_norm 传给 op，而 PyTorch 使用
`indexer.k_layernorm.weight`。改用参考权重后：

- T=16、block4、topk2：`QsaSelectRopeMask` 与 PyTorch `_select_tokens` mask
  **0 mismatch**；
- T=4 也一致。

因此 QSA prefill 的逐 query 因果选择已通过；Attention 侧还需接上该 mask 做完整
QSA prefill 数值对比。

## Attention 选择 mask 数值通过（2026-12-04）

Attention custom op 接受 `[T,T]` 选择 mask 后，T=2、逐 query 不同可见集合：

- 与 PyTorch 同 mask attention 对比 maxabs `5.59e-9`，通过。

结合 QSA mask T=16 0 mismatch，QSA prefill 的 mask 选择与 attention 消费路径已通；
还缺把 QSA 输出 mask 自动接入 Qwen4 layer 图。

## 一层 stateful EP2 rank catalog（2026-12-04）

新增两个 1 层 EP2 rank fixture：

- rank0：`MoeExpertPartialBf16Local`，local experts `[0,128)`，offset 0；
- rank1：local experts `[128,256)`，offset 128；
- 图包含 `state_in/state_out` 状态端口和 `partial` 输出；
- 两个 catalog 均通过 `NativeRequestCatalog::load`，state mapping 为
  `state_in -> state_out`。

测试 `RequestCatalogLoadsQwen4Ep2RankStateful` 通过。尚未把两个 rank 放进同一个
候选、执行 SUM 或 MiniNDN。

## 一层 EP2 合并候选（2026-12-04）

新增 `qwen4-ep2-layer.onnx`：同一图内包含两个 rank 分支

- rank0 `[0,128)`、rank1 `[128,256)` 的 `MoeExpertPartialBf16Local`；
- `MoeSum` 使用 rank ids `{0,1}` 和 epoch/layer/edge 校验；
- `state_in/state_out` 状态端口。

catalog 通过 `NativeRequestCatalog::load`，state mapping 为 `state_in -> state_out`。
测试 `RequestCatalogLoadsQwen4Ep2Layer` 通过。

未执行：本地 ORT 1.16 与 custom-op 库的 ABI 26 不匹配，数值运行仍需匹配的 ORT 1.26/1.32。

## 一层 EP2 数值运行（2026-12-04）

用本机 `/opt/onnxruntime-1.26.0` 的 C++ API 加载 `qwen4-ep2-layer.onnx` 与
`build/libndnsf-qwen4-custom-ops.so`：

- 两个 rank 分支均执行；
- `MoeSum` 输出 `partial`；
- `state_out = state_in + partial`，实测 `state_minus_sum=0.000000`；
- `partial_norm=0.002917`（非零）。

修复 `MoeSum` 输出形状为 `[1,T*H]`，避免 1D ReduceSum 广播成标量。

## EP2 错 rank 运行拒绝（2026-12-04）

新增 `qwen4-ep2-layer-inputs.onnx`，rank ids 和 sum config 作为图输入。本机 ORT 1.26 运行：

- `{r0=0,r1=1}`、epoch/layer/edge 匹配：`OK`；
- `{r0=0,r1=0}`：`MoeSum` 以 `QWEN4_MOE_SUM_IDENTITY` 拒绝。

这覆盖了重复 rank 的运行负例；错 epoch/缺 rank 仍待补。

## EP2 SUM 负例补齐（2026-12-04）

本机 ORT 1.26 对 `qwen4-ep2-layer-inputs.onnx`：

- 合法 `{0,1}`、epoch1/layer0/edge1：`OK`；
- 重复 rank `{0,0}`：`QWEN4_MOE_SUM_IDENTITY`；
- 错 epoch（输入 epoch2，期望1）：`QWEN4_MOE_SUM_IDENTITY`；
- 非 `{0,1}` rank（rank1=3）：`QWEN4_MOE_SUM_IDENTITY`。

三种错误均在 `MoeSum` 节点被 typed 拒绝。

## 40 层 EP2 结构数值复核（2026-12-04）

此前把 `state_out` 与"state_in + 最后一层 partial"比较，是多层图的错误检查；40 层状态是
所有层 partial 的累计。

用本机 ORT 1.26 重新运行 40 层 EP2 图：

- 最后一层 `partial_norm=5.546e-9`，**非零**（之前 printf 四舍五入显示 0）；
- `state_out` 两行完全一致（row_diff=0），说明逐层 `Add` 广播一致；
- 第 0 层 partial 非零。

这证明 40 层图的两 rank/SUM/状态传递结构可运行；数值幅度小是重复权重/输入尺度造成，
仍需用逐层独立权重和独立参考做正式数值验收。

## Qwen4 CPU 回归（2026-12-04）

`onnx-source` 重建后逐用例运行：

- Qwen4PleNgramIds...
- RequestCatalogLoadsLinearQwen4ToyFullAndComponent
- RequestCatalogLoadsQwen4ToyCatalogFile
- RequestCatalogLoadsQwen4StatefulContracts
- RequestCatalogLoadsQwen4Ep2Layer

全部 `No errors detected`。完整 suite 仍有 11 个非 Qwen4 失败。

## 40 层 EP2 catalog 加载（2026-12-04）

修正 40 层图的重复 `axesL`、拓扑排序和 `max_nodes` 后：

- 图 242 节点、1.6 MB；
- 本机 ORT 1.26 运行：final `partial_norm=5.546e-9` 非零，`state_out` 两行一致；
- `NativeRequestCatalog::load` 通过；
- 测试 `RequestCatalogLoadsQwen4Ep2Forty` 通过。

未完成：40 层逐步数值参考、MiniNDN 两轮。

## 40 层局部 MoE 独立参考

基于 `spec275@69dddbe9` 的 fixture，新增 Waf 原生目标 `qwen4-ep2-oracle`。
以 FP64 独立计算各专家前向、全局 top-8 权重、部分量和状态；在测试视图中将图内 top-1
改成固定的 top-8，并导出每层两个 rank 的部分量、SUM 和状态。第一步两个 rank 命中，
第二步仅 rank0 命中，续用第一步的 ORT 状态。共比较 324 个张量，包含每一步的两个公开输出。

- `./waf build --targets=qwen4-ep2-oracle,ndnsf-qwen4-custom-ops -j2` 通过。首次 Waf
  停在测试源文件归属登记，加入 `sourceComponents` 后重跑通过。
- `./build/qwen4-ep2-oracle tests/fixtures/spec275/qwen4-ep2-40.onnx "$PWD/build/libndnsf-qwen4-custom-ops.so"`
  使用本机 ORT 1.26.0 通过。部分量及 SUM 最大绝对误差 `3.48219e-10`，状态最大绝对误差
  `5.21786e-7`，采用 `2e-7 + 2e-5 × |reference|` 逐元素比较。第二步 rank1 逐层为零。
  临时副本中，交换首层两路输出在 `p0_0` 被拒绝，差 `1.01e-4`；把公共状态输出改接旧状态在
  `state_out` 被拒绝，差 `0.008625`；改写 rank1 专家起点在 `cfg1` 几何检查被拒绝。
- 原图 SHA-256 `5d8e05d49a6c5433d88e2357dcca121392e64751d1b0f699216c9187cacbd202`，
  oracle SHA-256 `371fd591b9fc58df2dda8c3bfc3150a6993f0b26b02065fcc914ba8e84e333c1`，
  custom-op 库 SHA-256 `13b2ea0c52557a010418e169987574f796a3d979b2a40258427927b3ca77de75`。
- 现有 `onnx-source --run_test='Spec182NativePlanning/RequestCatalogLoadsQwen4Ep2*'`
  命中 3 个用例、19 个断言，全部通过。其中 40 层仍为单一 `FullModel`。

本结果覆盖单 ORT 图的 routed MoE 和测试累计状态。该 fixture 没有完整 Qwen4 的 logits、
GDN/QSA/PLE 状态和 NDNSF 双 Provider 通信。两个分量须再由两份真实角色计划发布和取回。

## 本机算子和 C++ 回归

- `spec242-hybrid-cut-tests --run_test='NativePreparationContext*'` 通过 7 项、77 个断言。
  Qwen4 角色按封存的 custom-op domain 绑定本地绝对库路径和 SHA-256。缺摘要、摘要格式
  错误和库内容不符均在使用前拒绝。
- `QsaSelectRopeMask` 入口按 `[新 query 数, 历史和新增 key 数]` 生成选择。直接在 ORT 1.26
  中串接 mask 和 `Attention`，以 4 个历史 KV 和 2 个新 query 对照手算，输出 `2.0`、`1.75`，
  两份新增 KV 状态按序保留。旧的一维索引 `[0]` 仍选择第一个历史位置。二维 mask 的未来位置、
  空行和形状错误均在 `Attention` 入口拒绝。图内持久化 indexer 状态待接线。
- `MoeExpertPartialBf16Local` 从 ORT 已持有的 BF16 张量按字节视图访问命中行，每次 CALL
  省去 rank 的 gate/up 和 down 全量复制。保留固定 T 配置，采用 `0` 表示按真实 `[T,H]` 读 T。
  同一原生 oracle 复跑 40 层的 324 个张量并追加 `{T=2, H=64}` 两份局部分量。后者与 FP64
  最大误差 `1.28174e-10`。这组用例不测 35B 页驻留或内存峰值。对应探针 SHA-256
  `b79c4528fc820763ce9d77dcbdb3a7e9b2569ce6f7b6aa1dc46e7dc4bcc92df2`，库 SHA-256
  `a0f1a7dbe2c4c213c8d02c1936ae36209f2bcf20a391ca719e2b63a567b397f8`。
- 历史 11 条失败来自 4 个用例。复核 `origin/KVCache@8027f6c6` 及 `6eb7a851`、
  `c22104ff`，现有行为要求复用 runner 在当前请求重绑证据，最后一个 epoch 还须通知
  activation-only peer 自然退出。测试改为检查实际复用、证据身份及终端控制包，保留状态隔离。
  两条 Qwen3 模型用例使用 `tests/run-checks.py` 校验过的本机 `Q06-I4` 封存资产。全量
  `onnx-source` 在中间构建候选上通过 733/734 项，唯一失败是并行 Waf 重链接让当时运行的
  `/proc/self/exe` 无法重新打开。当前候选稳定后单独复跑该用例，通过 7 个断言。
  固定构建候选 SHA-256 `32747be524f4956339e67aaf645bea780f4a575a9084204ba96ac6b83305331a`
  完整重跑通过 **735/735** 项、`11,829,852` 个断言，耗时 `730.34 s`，CPU 时间
  `698.59 s user`／`23.29 s system`。该结果覆盖后续审查补丁前的原生候选。

## 一层 Gated DeltaNet 生成图及本地部署接线

- `generate-qwen4-gdn-ep2.py` 生成的图 SHA-256 为
  `d1fa984938c13fbf2f30b2ca36c2b2045b746e590157ee7369ff676fb87ae4db`。两次生成逐字节一致。
  `qwen4-ep2-oracle` 的第三个参数可运行该图，比较 `[5,7]` prefill 后 `[8,9]` append 与
  `[5,7,8,9]` 的完整重放。两份 conv/recurrent、两路 BF16 partial 和 logits 最大差 `0`，
  重置前缀状态则 logits 改变。该图带真实的 GDN 状态和 Toy 词表头，运行在单个 ORT session。
- 该图由实际 `NativeRequestCatalog::load` 封存后，rank0 选择 14 个节点、3 个 CALL，rank1
  选择 5 个节点、1 个 CALL。原生夹具还走通 material closure 和 entry 抽取，两个 rank 的
  权重和状态各归其 owner。最终一层准入用例通过 31 个断言，覆盖错范围、串 rank 状态、错边类型、
  错边角色和同一 CALL 中交换同形 successor。该用例未启动 NDN 端点。
- 复查发现本机 renderer 原先只用两次独立请求，Provider 的受限环境也不接收 shell 的库变量。
  Qwen4 渲染现在以 V2 stage roles 输出本机配置，绑定安装回执中的 custom-op 摘要，按封存的
  本地 source-cache 生成模型输入，并让原生 `Conversation` 持有会话 journal。静态审查固定在
  `69dddbe9` 加当前差异。MiniNDN 的 ACK/Selection、双向部分量和 checkpoint 仍需安装版实测。
- 本机依赖探针通过 ONNX Runtime 1.26.0、ndn-cxx 和 NAC-ABE；旧 Waf 配置的安装预检因引用
  Spec 273 临时 GGML SDK 拒绝。用维护安装器重建标准 DI 配置，继续保留该首个安装失败边界。
- 安装版部署的首次 `--offline --plan` 在 `DEPLOYMENT_INSTALLED_FILE_MISMATCH` 退出，当时全局
  安装还没有 `/usr/local/lib/libndnsf-qwen4-custom-ops.so`。两次安装调度因旧 Waf 配置包含
  `--with-tests` 而启动整套测试目标编译，在全局物料更新前停止。显式 `--configure` 关闭测试
  构建，沿维护的安装器刷新同一全局前缀。旧系统 pip 初始化失败，安装器的私有引导使用本机
  wheelhouse，通过 `PIP_CONFIG_FILE` 禁用索引；离线解析探针找到完整依赖。
- 全局安装核对 339 个原生文件，Provider 装载全局 DI 和 ORT 1.26.0，部署 `--offline --plan`
  已通过。改用已安装的 custom-op 库复跑 Waf 原生 oracle，GDN replay 误差仍为 `0`。同一个
  oracle 接通 `QsaProject → Concat → QsaSelectRopeMask → Attention`，用四个历史 token 加两个
  新 token 检查选择矩阵、部分 RoPE、历史 raw key、KV 和 Attention，mask 全匹配，其余
  最大绝对误差 `6.86963e-8`。逐 token 从零重放完整前缀，冻结 GDN 两轮结果
  `[247,234,108]` 和 `[56,169,114]`。oracle 与安装版 custom-op 库 SHA-256 分别为
  `354531ad68f3c862b48b802df4c5320c4dc10223a3420878233a09fade5eb16a` 和
  `ee21b262f788a54dae3e96bd1bc66ad33a57bf0d4579258a88183e4798cf23aa`。

### 安装版 MiniNDN 一层 GDN EP2

同机 4 个 MiniNDN namespace，wired-star 的每条链路 1 Gbit/s、0.25 ms；安装版 Provider
各占一个节点，以本机 source-cache 装载相同 ONNX 封存源。用安装版 renderer `--offline`、
`ndnsf-di cluster check`、`cluster up --timeout 140 --timing` 及 C++ `multiturn-oracle
--require-multi-token --require-fixed-role-conversation 2 3`。

| 尝试 | 配置摘要／前缀 | 结果 | 清理 |
| --- | --- | --- | --- |
| v1 | `7406640d23998a15` | root 操作目录存在非 root 所有的祖先，拓扑创建前拒绝。 | 未启动 |
| v2 | `d8c18a356e7ca8b7` | 私有 `/var/lib` 路径通过；catalog adapter 声明 `task`，请求为 `text-generation`，Requester preparation 拒绝。 | 13 项零残留、无强制退出 |
| v3 | `ab498ce562612616` | 任务修正后旧 planning graph digest 被拒绝。原生 SDK 重封描述符；ONNX 源摘要不变。 | 13 项零残留、无强制退出 |
| v4 | `e7a6ea289f36ac282` | 两轮完成并通过安装版 C++ 会话／固定角色检查。六个 token 独立对比全匹配。 | 13 项零残留、无强制退出 |

v4 boot `0b67db6c90634e9587a9bf7beae3935b`，catalog SHA-256
`7b4a2ec1460380b5b826f9738bd2d53f25560e8a602c2b4f7422884a5850928e`。源目录封存
manifest SHA-256 `c405f34331de61a862fdbf22dc87bb80d9fa41c8d1529acf3e5ead3e44faf674`。
本机结构化摘要 `results/spec275-local-gdn.XchYaZ/minindn-one-layer.json`。

| 轮次 | Requester wall／CPU ms | Rank0／1 CPU ms | token | 已提交前缀 | 两 rank 会话状态命中／重算 |
| --- | --- | --- | --- | --- | --- |
| 1 | 958.344／236.431 | 361.054／280.959 | `247,234,108` | 5 | 否／0 |
| 2 | 238.299／96.353 | 83.519／68.684 | `56,169,114` | 10 | 是／0 |

Requester wall 从提交前到该轮终态；每个 rank 每轮实际运行四个 epoch 和四次 SUM，双向每轮
各发布四份部分量，保护后发布计量为每方向 3,446 B。两轮各有两份角色 receipt，前缀摘要与
全 token transcript 一致。模型物料取自本机缓存，无 Repo actor。C++ 会话 oracle 未执行专项
checkpoint 认证审计。完整 40 层、PP2、FULL 及全尺寸模型仍待验收。

### 安装版 MiniNDN 一层 QSA EP2

`generate-qwen4-gdn-ep2.py --qsa-layer --deployment` 生成 49 个节点，包含两路 raw-key/KV
状态。用 raw-key 前缀长度提供连续文本位置，用每 token 的部分 RoPE 构造 QSA mask。全图的
两路 partial、两 rank 的六份 state 和词表 logits 与完整前缀重放误差为 `0`。重置前缀
会改变 logits。图 SHA-256 `a0e98c88e1886490ddcf94ff480686d83c6b7cc4f55a12b2c69eeb5c31b3941f`。

同一安装版和 MiniNDN 拓扑首次运行通过。配置 SHA-256
`a5937d6aac8c5d0a56186a6ffd5327736f689a9146b1529d3171bb0d928e1585`，
boot `7ca5bd4b32ed409aadeb503e56a0f89e`。Requester wall 为 `1113.616 / 397.567 ms`，
CPU 为 `362.708 / 156.554 ms`；分别得到 `247,234,108` 与 `56,239,11`，与从零重放一致。
安装版 C++ 会话 oracle 通过，每个 rank 每轮完成四次 SUM，两个方向各发布四份部分量。
首轮、次轮前缀为 5、10，第二轮两 rank 命中前一轮状态，旧前缀重算为零。
本机 source-cache 装载模型，13 项零残留、无强制退出。该结果覆盖单层 QSA 和连续文本位置。

### 安装版 MiniNDN PLE 与 GDN EP2

`generate-qwen4-gdn-ep2.py --ple-layer --deployment` 增加 PLE ngram、卷积及最近两个 token
的本地状态。ONNX `PleLayer` 从实际 `[T,streams,H]` 接收动态 T；两份最近 token 状态的
EOS 初值取自封存的 `PleNgramContext` 配置。ORT 直接比较两 token prefill、两 token append
与整段重放，logits、部分量、卷积及 GDN 状态最大误差 `0`，最近 token 精确一致。
图 SHA-256 `551cdb4ce466effa39f541d35c0cf4abc9360f6e2c9f6a14347e072371ede971`。

| 尝试 | 配置摘要／前缀 | 结果 |
| --- | --- | --- |
| v1 | `12b794522ab91872` | C++ 会话结构通过，首轮第二个 token 与重放不同。Provider runner 未接收计划里的 EOS，按零初始化。 |
| v2 | `7f77c09f9f9277a9` | 修正 runner 绑定后六个 token 与重放一致。C++ 会话检查通过，13 项零残留、无强制退出。 |

v2 boot `ac76ceca14fd4d5c974e3864e4e385dc`。Requester 两轮 wall `1154.4 / 303.296 ms`，
CPU `379.696 / 125.153 ms`，token 为 `98,250,92`／`177,44,191`。各 rank 每轮四次 SUM，
次轮命中会话状态并且无旧前缀重算。

### 四层和 40 层的跨层入口

`generate-qwen4-toy-stack.py` 组合 GDN、PLE 和 QSA，在 PLE 所在层保留两个 rank 的 token
依赖。原生 catalog 从源图实际 CALL 边界生成并校验计划。四层有 24 个步骤、10 条跨 rank
边，40 层有 240 个步骤、82 条跨 rank 边。Toy 在同类型层间复用固定的测试权重，router
系数按层缩放；FULL、PP2 和 EP2 使用相同的 Toy 权重与输入。
`qwen4-toy-stack-oracle` 从零重放完整历史。对比四层的 22 份状态和 16 份每层部分量/SUM，
40 层的 184 份状态和 160 份每层部分量/SUM，最大误差均为 `0`。四层 MiniNDN 六 token
`98,135,206`／`187,81,163` 与重放相同。

| 40 层尝试 | 首个失败边界 | 处置 |
| --- | --- | --- |
| v1 | `DI_NATIVE_ONNX_ENTRY_BUDGET` | 内联权重被多个 CALL 图重复复制。Requester 的 lease 报错出现在装配取消之后。 |
| v2 | `DI_NATIVE_ONNX_ENTRY_BUDGET` | 外置源通过 catalog，但角色物料将小于 1 MiB 的权重重新内联。 |
| v3 | `DI_ONNX_SESSION_CACHE_CAPACITY` | Qwen4 data-only 权重保留在角色共享外置文件后通过装配。两 rank 各需要 81／79 个会话，超过 Provider 默认 64。 |
| v4 | 通过 | 现有 `runner-cache-entries` 由宿主按每角色封存的 CALL 数配置。两轮 token、rank 状态接续和非强制清理均通过。 |

v4 保持同一 40 层输入、组网、请求时限和 64 MiB 角色装配预算。配置 SHA-256
`dd1f28430de05f3209a514b8fab94cc54cd6942c2711c24844e0dfd053afa5bb`，
boot `b33a1e2882a54900acf291664177af75`。ONNX、外置权重和 catalog 的 SHA-256 依次为
`dbad48a82a3fa94d71e3560bdfcd87646b08db0bbc1aeaed6b63bcca6d71573e`、
`e927b3eab52de923e51d45478844ce4a3a713e4997510e37937f6f249bf4f705`、
`42f39a932f594b56954e216c0a2d12f308c76fa0f1bb63e24d0569fd55a8bed6`。
本机摘要为 `results/spec275-toy-stack.Mm7K6mDM/minindn-toy40-ep2.json`。

| 轮次 | Requester wall／CPU ms | Rank0／1 CPU ms | token | 已提交前缀 | 双 rank 状态命中／旧前缀重算 |
| --- | --- | --- | --- | --- | --- |
| 1 | 4379.287／839.648 | 2859.465／2764.236 | `207,114,39` | 5 | 否／0 |
| 2 | 2123.114／397.738 | 1652.881／1609.076 | `96,113,33` | 10 | 是／0 |

沿安装版 renderer `--offline`、`cluster check`、`cluster up --timeout 140 --timing`
和 C++ `multiturn-oracle --require-multi-token --require-fixed-role-conversation 2 3` 执行。
两个前缀分别以 `[5,7]`、`[8,9]` 提交，每轮四个 epoch，每个 rank 每轮 160 次 SUM，
每个 epoch 两个方向各有 40 个独立部分量边。每方向每轮保护后部分量发布计量为 139,080 B，
口径为应用发布数据。六个 token 与从零重放逐项一致，两个 rank 的会话 lineage 检查通过。
模型由本机 source-cache 装载，13 个受管进程或 namespace 项自然退出。checkpoint 专项认证审计待验证。

原生 ONNX 回归候选包含 PLE state 绑定，通过 729 个用例和 11,829,315 个断言，
总 wall 741.04 s。该次回归的二进制早于 40 层装配的 Qwen4 外置物料策略，后者由 v4
安装版本机运行覆盖。完整模型 33 个 BF16 shard 在本机已检查的模型缓存、结果目录和 `/opt` 中未找到。

### 40 层 FULL 与 PP2 cut20

`generate-qwen4-toy-stack.py --mode full|pp2` 生成字节一致的 40 层 ONNX 与 BF16 权重。
图 SHA-256 `54f9ec0ddae132dbeb1accafd658520b9e9bfdf51a9586b5d2b5798715c4e82c`，权重摘要同
EP2 v4。每层执行一次 trunk、shared 和 residual，两个专家分片在同一 CALL 内相加。
`qwen4-toy-catalog` 由真实 ONNX 边界验证 FULL 的一个 CALL 和 PP2 的两个 CALL。FULL 角色的图和 entry
闭包为 14,695,667 B，PP2 的两个角色为 13,158,411 B／9,175,279 B，均保留共享外置权重。

| 布局与尝试 | 首个失败边界或结果 | 处置 |
| --- | --- | --- |
| FULL／PP2 catalog 初次 | `native role tensor identity is out of range` | 普通阶段沿用度为一的默认角色形状。只为真实 EP rank 封存张量分片身份。 |
| PP2 部署 v1 | `DEPLOYMENT_LOCAL_PROFILE_SPLITTER_INVALID` | renderer 校验单角色 FULL、两阶段 PP2 或同阶段双 rank EP2，按 stage 顺序读取角色。 |
| FULL 首轮实测 | 两轮完成，非强制清理 | 配置 `f0891648df274dce67c94c6dc26de7831a04d09ae23b6c6684e336c706687d13`，boot `d9f995e7c98941c2b4bd3eefd9f9efe5`。 |
| FULL 诊断采集 | 八个 epoch 的 744 份状态和 logits 逐项匹配，最大误差 `0` | 对比以完整历史从零执行的 40 层 FULL；两轮采样 token 与 EP2 v4 一致。 |
| PP2 部署 v2 | 三份受保护切点数据到齐。Stage1 把 `position_ids` 误判为需要自动合成的位置输入。 | 核对 `KVCache@8027f6c6` 后，沿 CALL 的显式 slot 绑定保留收到的位置张量，保留旧路径的位置策略检查。 |
| PP2 部署 v3 | 同一位置策略拒绝 | `NativeModelRunner` 新建 leaf 时清空了已核验的 entry 绑定。canonical leaf 直接调用后端工厂时保留该绑定。 |
| PP2 部署 v4 | 两轮完成，逐 epoch 验收通过。 | 配置 `3c3ca77245d08d7ac870155349ad3e58b8454f89180a08f34918bc6801114324`，boot `6f0663dcf3034ee39c347d26b4233d8d`。 |

| 布局／采集 | 配置 SHA-256 | 八个 epoch 的采集张量 | 对完整历史 FULL 重放最大绝对误差 |
| --- | --- | ---: | ---: |
| FULL | `2afe6d2124d447e97a5c5202d0176cae6053fa96895ada833504b9064de4a573` | 744 | 0 |
| PP2 | `3dc76548683e613dfdd7d441f8708e2516c3c8c661caa32a03e34eb89a8487c3` | 768 | 0 |
| EP2 部分量 | `3bccb8bafe603baf496581e4675c144af11894978438629353303ec1034bcbee` | 2,120 | 0 |
| EP2 两 rank SUM | `2f3297eedcbaa053153984b0c7950df9d84e5f12438e1dfd6a9dbd25a5bb6873` | 2,120 | 0 |

四次诊断采集使用同一全局 DI 候选，库 SHA-256 `28325921317e9fe9423828baf1f01452c6fddd9d11fa0e3272626ac377f6b03a`。
每次采集覆盖两轮的 prefill、两次 decode 和末尾状态提交。C++ oracle 逐 epoch 核对值、shape、dtype、
所属角色和完整的状态端口集合。PP2 的三个切点张量分别以原生产者名工作，每份在 Stage1 实际验证 8 次。
第二轮所有角色命中各自的 conversation 状态，旧前缀重算为零。各布局生成 `207,114,39`／`96,113,33`，
提交前缀为 5／10。单 Provider 有 12 项自然退出，两 Provider 有 13 项自然退出，无遗留 namespace 或接口。
诊断摘要 `results/spec275-toy-serial.BTkMMlo7/minindn-verified.json`。

| 布局，关闭张量采集 | Requester 两轮 wall ms | Requester 两轮 CPU ms | 分布式数据观察 |
| --- | --- | --- | --- |
| FULL | 2271.428／400.210 | 314.403／137.101 | 单 Provider。 |
| PP2 | 2129.810／600.726 | 399.124／177.645 | 每轮 12 份切点发布，保护后的应用发布计量为 11,738 B。 |
| EP2 v4 | 4379.287／2123.114 | 839.648／397.738 | 每个 rank 每轮 160 次 SUM。 |

三个记录来自本机 1 Gbit/s、每链路 0.25 ms 的正确性运行。Requester wall 从本轮提交到终态。
这些单次数据用于解释 Toy 路径，正式性能资格仍需匹配候选、资源和重复轮次。

复现时由 Waf 构建 `qwen4-toy-catalog` 和 `qwen4-toy-stack-oracle`。在独立输出目录先执行
`generate-qwen4-toy-stack.py stack.onnx --mode MODE`，再执行
`qwen4-toy-catalog stack.onnx stack.layout.json stack.catalog.json`。用
`generate-qwen4-toy-stack.py INPUTS --mode MODE --catalog stack.catalog.json` 制备 renderer 的输入。
诊断采集另建一组 inputs，FULL 或 PP2 加 `--capture outputs`，EP2 分别加
`--capture partials` 和 `--capture sums`。部署沿前述安装版命令运行。比较器的首两个参数是 FULL
图和安装的 custom-op 库，随后在 FULL 下传入一个、PP2 或 EP2 下传入两个 Provider 的
`.kv-complete` 目录。EP2 最后附加 `partials` 或 `sums`，用于校验完整的预期端口集合。

配置负例仅修改同一部署的自定义库 SHA。安装版 `cluster check` 返回
`DEPLOYMENT_CONFIG_INVALID:provider.parameters.custom-ops.sha256:custom operator library digest mismatch`。
源图负例改动 SUM 层号时，原生 catalog 拒绝跨层规约且无 catalog 输出。删除一个专家组时，生成工具
在图覆盖校验处拒绝，缺失 rank 的运行时边界由原生 SUM 缺 contribution 用例覆盖。
最终候选的 `tp-tests` 通过 8 个定向用例、208 个断言，包含
`GenerationBoundPeerAdmissionIsStrictOnEveryDeliveryPath`、`SealedSumRequiresEveryDeclaredContribution`、
`SealedStepRejectsDuplicateContributionsForOneSlot`、`LatePartialFailsTheUnitInsteadOfReducingASubset`
和 `CancellationTerminatesTheUnitExactlyOnce`。这些用例覆盖生产 worker 侧的依赖准入与终态，
独立于 MiniNDN 的正向两轮数值测量。
在装配预算修正候选上复查 T02 的会话故障边界。Waf `native-sampling` 的
`FullContextAppendAndAuthenticatedRestore`、`AbortFencesCopiesAndCancellationDuringPromotion`、
`DurableGateRejectsCancellationAndNeverRollsBackPublishedParent` 共通过 28 个断言。实际
`NativeConversationCoordinator` 拒绝重复提交、错父 checkpoint、缺一个角色收据及取消后的旧尝试。
验证提交前取消时未写新 checkpoint，恢复时仍以已认证的 checkpoint 为准。夹具控制 Provider 收据和取消时机。
`onnx-source` 的 `NativeProviderRuntimeRejectsMissingDecodeStateBeforeRunner`、
`NativeProviderRuntimePreservesCommittedStateAfterFailedDecode` 和
`ExecutionAttemptAuthorityRejectsOldCancelledAndDuplicateTerminal` 通过 34 个断言，核对
未调用 runner、失败后保留旧状态及终态去重。原始输出在 `catalog-material-budget-check/`。
最终宿主部署回归在要求的 venv 中通过 1,047 个用例，wall 162.26 s。
最终原生 `onnx-source` 通过 729 项和 11,829,311 个断言，wall 742.16 s。
Waf 测试二进制 SHA-256 `ae1ade23a1a9a9eeaf7eea4a7da875bcb8bad2ff251a3d955df810b9841b001d`。
该候选包含 canonical leaf 的位置输入绑定，并使用由测试资产准入校验的本机 Q06-I4 夹具和真实装配 worker。

归档 `results/spec275-toy-serial.BTkMMlo7/minindn-closeout.json` 保存成功和失败尝试的请求时序、
首个失败点及清理统计。核对归档可读、受管进程已退出且目录无挂载后，按 18 个本轮运行目录的清单
移除临时凭据、Provider 物料和原始采集，文件系统实测释放约 1.48 GB。保留固定配置摘要、
每轮统计、张量对照结果和可复现夹具。逐元素采集可从本机夹具重跑。清理回执见同目录
`minindn-cleanup.json`。

### T01 本机物料复核

`~/.cache/ndnsf/qwen4-35b-a3b/source` 有配置和元数据，完整 safetensors 数为 `0/33`。
唯一下载残片长 335,173,575 B，读取本地 safetensors header 中 12 个张量的末尾偏移后，
其完整长度应至少为 3,840,087,952 B。T01 仍需完整本机源权重和冻结的实际 ONNX 导出。
Toy 的已验证安装链由 `DI_NativeRequester` 创建 `NativeFilesystemSourceProvider` 和
`NativeFilesystemArtifactPublisher`。Provider 从认证的角色闭包获取选中的文件范围，逐块校验
摘要后生成角色 sidecar。按 111 GB 文本物料，原生块上限为 1 MiB，单个 manifest 或 receipt
对象上限为 64 MiB。T01 先核对真实导出后两种索引的编码大小、角色闭包和制备峰值，随后执行
单 Provider 两轮实测。该核对使用现有本地缓存机制和角色认证条件。

### T01 实尺边界验证

111,036,131,864 B 的文本物料至少需要 105,893 个 1 MiB 块，超过 `NativeCanonicalOnnxAssembler`
原有的 65,536 条回执记录上限。按原生四字段回执，JSON 标记数也会超过旧上限。复核
`KVCache@8027f6c6`，该分支使用相同的计数限制。修复让本机发布与读取共享 131,072 条记录的上限，
使用原有 64 MiB 字节上限和解析预算预留。保留已安装的五参数解析符号及远端路径行为。

Waf `onnx-source` 定向验证通过 4 个用例和 188 个断言，包括 110,000 条本机回执接受、65,537 条
远端回执拒绝、本机上限加一拒绝、局部范围内容校验与旧 owner 回执。合计 wall 132.67 s，进程峰值
RSS 为 1,110,024 KiB。测试二进制 SHA-256 `b55feeea842da6a93146cd13775d7e109063622f2168abc4a9e17d4326965a7b`。
安装版 DI 库 SHA-256 `593198b7092c3b79aecce6759dbc6dc3cff04a8eb08009758d81348ed8783c19`，
`nm -D -C` 核对新旧解析符号同时存在。`results/spec275-local-receipt.aNSBIyZh/native-regression.log`
含选择器和实测资源数据。

同一安装候选运行了 40 层 Toy FULL 的本机 MiniNDN 两轮。配置 SHA-256
`a671c40ac6dd4eb7ff6c33a8acfa99d11e9667c915497455985d86e9c5e41016`，boot
`2a27b59337fe46d78e0ea27e63b9f442`，日志确认 `rootFetch=local repoFetch=skipped`。
两轮 Requester wall 为 2585.469／367.657 ms，CPU 为 317.487／141.745 ms。token 与 T00 一致，
次轮命中状态且无旧前缀重算，12 项自然退出。结构化摘要与清理在同一结果目录，临时运行目录已移除，
文件系统可用量增加 38,719,488 B。此运行验证安装读取链，11 万条的覆盖来自原生回执定向用例。

本地下载残片包含完整的 `model.language_model.layers.1.ple.ple_embedding.ngram_embedding.shard_0.weight`。
读取该范围，得到 320,007,168 B 的 `[1250028,128]` BF16 表，范围实测 SHA-256
`26bcf7b7ea674f9abdb4766de54f8e8fb3e2bec86dc13917aad262ad2c6b3609`，该值只标识本机样本。
直接用安装 ORT 1.26.0 运行 `PleGather → Cast`，两种输入各对比五行、640 个 FP32 值，均逐位
一致，越界行由 `QWEN4_PLE_ROW` 拒绝。独立 C++ 探针直接按源偏移读 BF16 字节对照。

| 表 | 逻辑字节 | 进程峰值 RSS KiB | wall s |
| --- | ---: | ---: | ---: |
| 残片中的第一个逻辑 shard | 320,007,168 | 26,032 | 0.02 |
| 插入四行样本的稀疏实尺表 `[160003584,128]` | 40,960,917,504 | 26,256 | 0.04 |

实尺表占用 16,384 B 磁盘块，探针确认了 4 GiB 以上的偏移和末行。源范围描述、图、探针和日志在
`results/spec275-real-ple-probe.8q1kjnNH/`；探针结束后移除源硬链接和稀疏副本。真实 128 个
PLE shard 的内容与完整模型执行仍待本机正式工件验证。

### T01 输出头验证

固定版本的 `Qwen4MoeTextGatedResidual` 输出 mixer 使用 `use_combine=False`。
四流经过分组 RMSNorm、低秩门和流维平均，再直接送入 `lm_head`。原 ONNX
`HcMix` 始终申请第二个输出，因而拒绝这种调用。复核 `KVCache@8027f6c6`
的对应算子范围，无 Qwen4 `HcMix` 实现。修复在现有算子声明可选第二输出，空注入
标记配单输出，普通层继续用双输出。

Waf `qwen4-ep2-oracle` 的独立 FP64 手算对照覆盖同一 ORT session 中的
`T=2` 和 `T=1`，head logits 最大绝对误差 `6.63267e-08`。空注入配两个输出在
执行时被拒绝。40 层两步专家部分量和状态、双 token 专家 prefill、QSA 缓存用例通过。
该对照使用小型 FP32 输出头。

在 ORT 1.26.0 CPU、BASIC 优化、单线程下，用形状 `[248320,2048]` 的合成 BF16
外置词表比较两种表达。文件逻辑长度 1,017,118,720 B，五个非零样本覆盖首末行与分块
边界。两次调用共 744,960 个 logits 与独立 C++ 标量对照精确一致。

| 表达 | 初始化后匿名 RSS KiB | 第二次执行后匿名 RSS KiB | 进程峰值 RSS KiB | 总 wall s |
| --- | ---: | ---: | ---: | ---: |
| 整张 Cast 后 Gemm | 1,994,504 | 1,996,340 | 3,997,788 | 3.76 |
| 循环中每 512 行 Slice、Cast、Gemm | 8,000 | 20,000 | 1,029,864 | 1.34 |

分块路径触及约 1,009,864 KiB 文件映射页。表中的运行时间仅对应稀疏合成物料和该次
探针。脚本、C++ 实测入口和日志在 `results/spec275-final-head.M8jJEsva/projection/`。

将单输出 mixer 和分块 BF16 投影接入 40 层 Toy 后，`qwen4-toy-catalog` 封存
14,641,095 B 的 FULL 角色与入口闭包。安装版 custom-op SHA-256 为
`315377516e1baad1d94e190c6f12857980a0005e19081bbdadb4e89e94d30a03`，采集运行的
配置 SHA-256 为 `4cb1ab08c7c9a47c55a2b4eb7c011899a81712b1c681c7e5bcd17b44b4fc97e7`。
安装版 `cluster check`、`cluster up` 和 `multiturn-oracle` 通过。两轮各生成三个 token，
次轮命中会话状态，旧前缀重算为零。Requester wall 为 3013.102／417.111 ms，CPU 为
291.979／125.358 ms。原生全历史重放覆盖 744 个采集张量，最大绝对误差 `2.98023e-07`。
采集路径的目录选择器经修正后直接重放已生成的原始采集。三次本机运行每次 12 项自然退出，
清理 3 个运行目录，实测释放约 118.7 MB。配置、图摘要、运行及清理见同一结果目录。

实尺探针使用合成矩阵，安装运行使用 Toy。完整 checkpoint 仍为 `0/33`，正式 ONNX
制备和真实模型 FULL、PP2、EP2 资格尚待完成。

### T01 本机权重制备

安装版 `prepare-qwen4-onnx-weights.py` 的 SHA-256 为
`06d11b4b280d08e5de0a60c4cd3418a1a2f5ff34d0de9c631d2ff3fd582e661d`。
用 Python 3.8、ONNX 1.17.0 在 checkout 外运行。宿主回归
`test_qwen4_onnx_weights.py` 的两组用例通过。正向检验原始 BF16／I64 位元、128 个 PLE
分片的数字顺序以及已有目录拒绝。反例确认改值、截断、缺 PLE 片、不同 shape、索引错绑
均拒绝且没有发布物料目录。

| 安装版制备输入 | 产出 sidecar B | 制备 wall s | 制备峰值 RSS KiB | 安装版 C++ ORT 复读 |
| --- | ---: | ---: | ---: | --- |
| 两个合成 safetensors，跨文件拼接 128 个 PLE 小片 | 65,804 | 0.19 | 40,632 | 2,827 个 PLE 值逐位一致，同时校验 BF16 词表和 I64 元数据 |
| 4 GiB 稀疏跳过区后嵌入下载残片中完整的 320,007,168 B PLE 张量 | 320,072,972 | 10.52 | 41,600 | 从 `[1250028,128]` 中抽读 640 个值，逐位一致 |

两次 C++ 复读均验证越界行由 `QWEN4_PLE_ROW` 拒绝。第二组真实张量的源偏移
为 4,294,967,536 B，产物中的该范围与下载残片 SHA-256 完全一致。
摘要、生成脚本、原生对照及清理回执保存在 `results/spec275-onnx-weights.Od5tWJ70/`，
大探针输入与输出按本次路径清理，释放约 640 MB。源残片仍为 335,173,575 B。
上述结果验证权重制备阶段。真实的 33 个源分片、正式快照清单和完整 ONNX graph 仍待接入 T01。

### T01 FULL 图编译与装配

安装版 `prepare-qwen4-onnx-graph.py` 读取 SHA-256 为
`14f1a7430d1af641c545ad54bff3c0541994dc5a8061cd58245ff6f484a0b1ba` 的官方配置，并依
权重表引用外置范围。用 111,036,131,584 B 逻辑长度的稀疏合成权重验证 40 层、
92 组状态、160 个专家视图、BF16 PLE 表和 485 个词表投影块。安装版在 checkout 外
生成相同图摘要 `df8cb0b12d03595c206114e8533da8427e7103974c2ce90590fb3d1efd51571a`，
最终编译器 SHA-256 为 `061c2a640395884f4a6f50cb7d548ec9bbf2a1040a2b25289b0baf552a13561e`。
编译 wall 0.27 s、峰值 RSS 51,788 KiB，sidecar 为同 inode 的链接。修改配置时返回
`QWEN4_GRAPH_CONFIG_DIGEST`。审查后补测截短的 PLE 表，输出目录创建前即得到
`QWEN4_GRAPH_WEIGHT_CONTRACT`。该探针检查形状与 64 位范围，未读取真实权重或创建全尺寸运行时 session。

缩小权重的同构图首次经原生目录检查返回 `DI_NATIVE_ONNX_SHAPE_INPUT_UNSUPPORTED`。
按 `PleGather` 实现补 v1 shape 分析声明后，`qwen4-toy-catalog` 封存并装配出
23,369,497 B 的 FULL 角色闭包。另从官方 PLE 源码确认，当前 EOS 在哈希时应使用它
之前同段的历史，随后才重置。复核 `KVCache@8027f6c6` 同区域，已有 shape policy
但无此 Qwen4 算子和 n-gram 路径。Waf `onnx-source` 的 PLE/EOS/BF16 定向回归通过
3 项、108 个断言。原生 40 层重放另校验了 92 组状态及 120 个部分量和本地求和张量。
小夹具使用两个词表分块，C++ 直接从 sidecar 读取 BF16，并以独立 FP64 点积逐项核对
两个块拼回的 logits，最大绝对误差 `2.12293e-07`。

安装版 MiniNDN 通过 `cluster check`、`cluster up` 和 `multiturn-oracle`。最终配置
SHA-256 为 `a2c7e1361fc60f1dd351bf014485a8d75734318c79bd576f53efdfdaffc5328d`，
custom-op 库为 `f271fbffd1cfb95fb77965ce13b46829107321734427b78bac9d8d19b5e6c98e`。
两轮 token 为 `[238,236,60]`／`[156,241,236]`，次轮命中已提交状态，旧前缀重算为零。
全历史重放核对 744 个实际采集张量，最大绝对误差 `9.08971e-07`。Requester wall 为
7511.195／425.241 ms，CPU 为 386.978／146.671 ms。三次运行各 12 项自然退出。
图、配置收据和运行时序在 `results/spec275-compiled-full.nfqw4LCL/`，清理三个受管运行目录
及大形状探针的空稀疏链接。最终的编译器和安装入口验证记录位于其中的 `final-static/`。

合成物料由编译器要求的张量名称和维度生成，用于核查图结构和执行链。正式目录仍需由官方
索引、tokenizer 和真实 sidecar 封存。合成 sidecar 比账面文本权重少 280 B，待以真实索引
检查这些剩余字段与 PLE 配置推导是否一致。本机完整官方 shard 仍为 `0/33`。

### T01 FULL 目录封存

Waf 安装的 `ndnsf-di-qwen4-catalog` 从 checkout 外读取实际编译图回执和已封存资产清单。
新入口与原测试工具共用 `buildQwen4OnnxLayout`。原有 FULL、PP2、EP2 的测试目录逐字节
一致，后两者仍为两段三条边、240 步 82 条边。最终安装工具 SHA-256 为
`2888760573ff9b09a3f3b36a85ccbfaa354fc2736c4c8ab537f91fddc83662d3`，缩小权重
FULL 目录 SHA-256 为 `e37c72b2062e70773eca55412fef73dbbe4cbb612b0dff53915d4dd4a28121b2`。

初次检查按外置文件大小估算角色权重，原生封存拒绝了遗漏的小型内联 initializer。改用
实际角色消费的 initializer 字节数后，两种偏移的探针均得到 19,190,309 B：

| 外置权重 | 逻辑字节 | 首个范围偏移 B | 封存 wall s | 峰值 RSS KiB |
| --- | ---: | ---: | ---: | ---: |
| 缩小权重 | 19,183,408 | 0 | 1.10 | 77,876 |
| 同权重加稀疏前缀 | 4,314,154,800 | 4,294,971,392 | 18.51 | 77,136 |

后者与前者的 canonical graph 摘要、状态端口和角色消费字节一致。原生入口拒绝了
同样长度的改值 sidecar、已重新摘要的同形状态交换和附加非状态端口。部署生成器在
`--plan` 阶段拒绝了替换 tokenizer 后重新封存的资产清单，错误为
`DEPLOYMENT_CATALOG_ASSET_IDENTITY_MISMATCH: model_manifest_digest`，未生成工作目录。
专用 venv 的部署准备及配置回归共 1,048 项通过，耗时 165.17 s。

原生目录通过已安装的部署生成器和 MiniNDN 同一 Provider 两轮测试。最终配置 SHA-256 为
`254eae662cdeb517900211f62430ff3b5c9b61ed0f592e5d9f6383c46bc435e1`，source-cache
提供模型。两轮各生成 3 个 token，第二轮状态命中，旧前缀重算为零。Requester wall 为
6938.495／426.459 ms，CPU 为 317.480／166.565 ms。744 个 Provider 采集张量通过全历史
重放，最大绝对误差 `9.08971e-07`。两次本机运行各 12 项自然退出。清理受管运行目录及
拒绝和偏移探针中的大文件。命令日志、配置收据和清理记录在 `results/spec275-native-catalog.SkbfbvuL/`。

封存与部署验证使用缩小权重。本机完整官方 shard 仍为 `0/33`，正式 tokenizer、资产清单、
以及真实 35B CPU 的 FULL、PP2、EP2 推理仍待验收。

### T01 官方快照与资产封存

从 [Qwen 官方固定修订](https://huggingface.co/Qwen/Qwen4-35B-A3B/tree/849378c8db0d4537b7c6731738147378729d8920)
固定 33 个 LFS 分片的 SHA-256 和文件长度，源文件合计 113,646,722,552 B。已核对索引及部署元数据，
LFS tokenizer SHA-256 为 `acfb8b5f1aefe5b6705cb33f4bd82e0525efcd6c26658f26a15397696983262e`。
安装的 `qwen4-35b-a3b-source.json` 与仓库源清单摘要一致，为
`fe59e6fd78a87cfc47a363cc120f7d1e4f31da2cea29675a82b16febc279f486`。

| 检查 | 结果 | 用时与峰值 |
| --- | --- | --- |
| `probe-source-headers.py`，33 个 HTTP Range 文件头经安装版 packer 解析；再由安装版 compiler 生成 ONNX | 1,466 个源张量，1,102 个文本张量，128 个 PLE 分片拼成一表。111,036,131,864 B 文本 sidecar 的范围通过，436,377 B ONNX，40 层、92 组状态。sidecar 只占稀疏结构空间。 | 13.02 s，57,464 KiB RSS |
| 安装版 `ndnsf-di-tokenize-input --no-special-tokens`，官方示例文本及含字面 `<think>` 的边界 | 普通文本 11 个 ID 与官方一致，解码还原原文。字面控制字符串由兼容 tokenizer 编为 `[220,248068]`，官方聊天用户内容为 `[361,26003,29]`。 | 1.52／1.44 s |
| 安装版 compiler 资产封存和 C++ catalog，缩小权重与官方 tokenizer | 6 个资产角色通过摘要验证。原生 catalog 绑定 manifest，替换 tokenizer 与错清单摘要均返回指定错误且未留下输出。初次夹具修订不一致由 native 拒绝，修正夹具后发现并修复 `modelContract.vocabularySize` 字段。 | 3.49 s，205,500 KiB RSS |
| `python -m unittest discover -s tests/python -p test_qwen4_onnx_weights.py` | 两组权重封装测试通过。 | 1.435 s |

实文件缺失的首个边界是本机源快照预检。4 个 worker 从已核对的官方修订下载完整分片；每个分片经长度和
SHA-256 核对后进入本机缓存。同时启动了等待完整快照的封存流程，依次执行安装版 packer、正式 FULL 图编译和
原生 catalog。结构探针和资产交接仍未执行真实 35B 推理。原始输入与日志见
`results/spec275-official-source.y6v4Serv/`，其中稀疏结构 sidecar 不作为运行输入。

正式分片 33 中独立读出的 PLE 280 B 元数据与算子构造一致，覆盖 3 个乘数、16 个桶偏移和 16 个桶大小。
该范围的 SHA-256 为 `30e297278d41eea21176007a145341867bce6a3aa41087e2eaeef905a58d406b`。

安装版 `prepare-qwen4-minindn-profile.py` 冻结两轮输入。正式模板中的用户文本已经安装版 tokenizer
核对。用相同 profile 生成器、官方 tokenizer 和缩小权重走 `prepare-native-deployment.py --offline`、
安装版 `cluster check`、`cluster up --timing`，配置摘要为
`d4a9fdeeca0b97b5cd08e438fa314e1f78d8e5fb948917b2e10bf0741739334f`。
两轮各生成 3 token，第二轮命中原角色状态并复用 5 个前缀 token。按 C++ 全历史重放检查 744 个
Provider 张量，最大绝对误差 `9.08971e-07`。Requester 从提交至完成为 5,842.368／426.203 ms，
进程 CPU 为 344.689／157.271 ms。错 tokenizer 与超词表 token 在配置生成前被拒绝。
8 个受管进程自然退出，删除本次独占的 83,882,446 B 工作目录。命令及清理收据与结构探针同目录。

正式 FULL 的回放入口复用 C++ `qwen4-toy-stack-oracle --fixture FILE`。该入口读取冻结的提示、停止 token
和生成长度，从源图读取词表大小和 PLE 初值，按文件加载外置权重。每个前缀从空状态独立执行，比较实际
Provider 的每份状态和新增 token 的 logits。正式运行和单独回放使用同一输入文件，通过 cgroup v1 的
`memory.limit_in_bytes=200000000000` 限定整组内存，退出时留存峰值与内存限额失败计数。

补测使用 `profile-replay-final`。安装版 renderer 产生配置
`039b61a6ca1e6971616c006928618cb2d6f1148e504077f8b74051f3378ddfcc`。
两轮提交至完成 7,763.825／431.423 ms，CPU 345.491／154.682 ms。文件式回放耗时 0.37 s，峰值
62,756 KiB，744 个张量最大绝对误差 `9.08971e-07`，两轮 ID 与 Toy 既有逐步参考相符。旧 EP2 回放
入口通过，超范围 token 与错停止 token 精确拒绝。宿主部署回归通过 1,007 项，耗时 165.40 s。
8 个受管进程退出码为零，清理 83,882,509 B。正式依赖顺序为完整下载及 SHA-256 校验、pack/graph/catalog、
本机 MiniNDN 两轮、最后执行源图回放。等待和运行边界由 `formal-full-supervisor.log` 与子阶段日志记录。

### T02 正式编译器的 PP2 预验收

从官方文件头构造的 111,036,131,864 B 范围表经 `--mode pp2` 生成 438,640 B 图，40 层、92 组状态，
0.33 s，51,848 KiB。用缩小权重运行安装版目录封存和 MiniNDN，cut20 仅有三条出入边。
首个失败为目录误把 PLE 非零初值视作每角色一份，复查原生状态端口后按端口名核对第一段所有权。
改成 cut19 的回执被拒且生成空 stdout。相同输入下默认 FULL 目录、图和 layout 的字节一致。

MiniNDN 配置摘要 `3d4dc4f42d18ddc9081b814ab53464e4085f8f96a5459fe02ba04227db50dc20`。
两段各自保留状态，两轮各生成 3 token。C++ 从完整历史重放缩小的 FULL 图，比较 768 个张量，
含八个 epoch 的三份切点输出，最大绝对误差 `9.08971e-07`。Requester 提交至完成
3,765.873／646.441 ms，进程 CPU 404.524／203.051 ms。9 个进程退出码为零且无需强制退出，
清理 86,053,926 B。证据在 `results/spec275-official-source.y6v4Serv/pp2-installed/`。

### T03 正式编译器的 EP2 预验收

安装版目录封存了 40 层、240 个步骤、两份 92 对状态、2 条 ingress 激活边和 80 条双向专家部分量边。
最初 rank1 直接读取 epoch 输入，原生准入拒绝该边。改为由 rank0 向 rank1 交付 embedding 和
token 切片，后续调用复用同一份本地切片。两份既有 FULL/PP2 图及本机原生目录保持字节一致。

在相同缩小权重和同一冻结输入下运行两种 capture。文件式 FULL 回放检查如下，每轮均生成 3 个 token，
每次运行均含 8 个 epoch。各次退出和清理记录见 `results/spec275-official-source.y6v4Serv/ep2-installed/`。

| EP2 采集 | 张量数 | 最大绝对误差 | Requester 提交至完成 ms | Requester CPU ms |
| --- | ---: | ---: | --- | --- |
| 每 rank 的专家部分量、状态和词表输出 | 2,120 | `9.08971e-07` | 9,332.101／3,245.656 | 956.792／526.758 |
| 每 rank 的规约输出、状态和词表输出 | 2,120 | `9.08971e-07` | 11,550.554／3,701.794 | 1,214.578／561.293 |

两次均有 9 个进程自然退出，共清理 259,593,407 B。独立 PP2 文件式回放复查 768 个张量，误差同上，
清理 86,055,464 B。正式验收仍需收集真权重运行的实际专家 ID，并复核激活、等待及内存峰值。

缩小权重通过安装版 kernel 的专家轨迹复查。配置摘要
`e723cee4538ed66e9a8e5088b5c57704389bdad85a0ccfcb5107f88f80aaaefe`，采集目录为
`results/spec275-official-source.y6v4Serv/ep2-routing-trace/partials/`。
两 rank 各有 320 条记录，涵盖 40 层和 8 个 epoch。每 token 的全局 top-8 一致，两个 rank 分别执行
1,598 和 1,602 次本地专家，合计覆盖全部命中。注入 rank1 越界执行记录被指定诊断拒绝。
同次 C++ 全历史回放仍通过 2,120 个张量，最大绝对误差 `9.08971e-07`。
9 个进程自然退出，清理 93,074,059 B。

复查 `origin/KVCache@8027f6c6` 的 Qwen adapter 和集成用例，没有同一 Qwen4 算子及日志实现。
改由 BF16 专家贡献累加完成处记录 ID。Waf 构建后，4 个定向原生用例通过 112 项断言，其中组件
用例验证命中、跳过的槽位与数值。安装版库 SHA-256 为
`42bb1168f209ab001315840d5c764ae3a5b0c69c44945f99154b23bbb7aac1c3`。
首次诊断 Waf 调用命中默认无测试配置，复用该验证树的显式 WAFLOCK 后通过。

安装版 MiniNDN EP2 用同一缩小权重跑两轮。对照 C++ FULL 全历史重放的对应后缀，40 层、8 个 epoch
的 3,200 个全局 top-8 槽位一致。两 rank 实际计算 1,598／1,602 次，2,120 个张量仍通过原容差，
最大绝对误差 `9.08971e-07`。篡改两侧同一全局选择并维持两 rank 相互一致，仍被 FULL 对照拒绝。
Toy 部署使用源资产的官方停止 ID。Toy 回放要求停止 ID 落在缩小词表，沿用 255；两轮都以生成长度上限
结束。正式候选的部署与回放使用同一个冻结 fixture。整组峰值 772,812,800 B，退出校验通过后清理
93,009,981 B。证据在 `results/spec275-official-source.y6v4Serv/expert-execution-ep2-smoke/`。

### 同核心配额计时入口

同一缩小权重和有线拓扑分别完成三种布局的两轮计时演练。FULL 配置 `provider-0=[0,2]`，PP2/EP2
配置 `provider-0=[0]`、`provider-1=[2]`，Requester 固定在 `[4]`。`cluster up --cpu-placement`
在每个进程取得身份时核对实际 affinity。使用常规运行保留逐轮时间戳，分开捕获 KV、logits 和专家轨迹。
最初尝试的 `--performance-only` 在本机 source-cache 准入处拒绝；该模式也会关闭所需的逐轮统计。

| 布局 | 首轮／暖轮 TTFT ms | 首轮／暖轮提交至完成 ms |
| --- | --- | --- |
| FULL | 6,061.462／156.285 | 6,175.364／270.650 |
| PP2 | 3,021.510／191.091 | 3,283.271／413.101 |
| EP2 | 6,284.887／757.152 | 7,099.801／1,731.255 |

这些数值只用于检验计时链路及测试资源配额。正式计时用固定 35B 权重另行执行，日志与收据在
`results/spec275-official-source.y6v4Serv/cpu-placement-quiet/`。

缩小权重的 EP2 常规计时运行在清理前核对 Requester 实际输出。两轮分别生成 `[238,236,60]` 和
`[156,241,236]`，与 C++ FULL 全历史重放逐 token 一致。更改单独参考文件的第二轮末 token 后，检查
在指定轮次拒绝并保留本次运行目录。恢复正确参考后复用同一运行结果完成对照和清理，未重跑推理。
收据在 `generated-token-timing-smoke/` 与 `generated-token-timing-negative/`，正式计时复用该检查。

以两侧原生收据按 epoch 和 Data 名称核对收发后，每轮 FULL 的跨 Provider 对象为 0；PP2 有 12 个 cut
对象共 23,895 wire bytes、3 个反向反馈对象共 4,880 wire bytes；EP2 有 8 个 ingress 对象共 17,674
wire bytes，以及双向各 160 个部分量对象、各 304,964 wire bytes。这些数字覆盖已准入的对象，
统计不含 NFD 控制、Interest 和链路头。修改一份 EP2 接收收据的 wire 字节后，检查以指定错误拒绝。

用缩小权重复查正式采集脚本 `metrics-integration-ep2`。实际 CPU affinity 为 `[0]`、`[2]`、`[4]`，
模型由 source-cache 提供。部署／推理用时 3.972／24.383 s，整组内存峰值 738,762,752 B，限额失败为 0。
两阶段在宿主块设备 `252:0` 分别写入 2,170,880／120,193,024 B，读取增量均为 0。独立定长直读写验证
相同口径的读写增量各为 16,777,216 B，证明缓存命中时的零读量不会被文件大小代替。真实权重的 pack、
graph、catalog、部署、推理和回放均加入同一 200 GB 预算的阶段收据。缩小权重运行退出后清理
86,140,801 B，证据保存在同一结果根目录。

同一 EP2 夹具以 `--cold-weights` 复查部署阶段的页缓存归属。权重 sidecar 原有 19,185,664 B 驻留；
按文件清理后 `fincore` 确认为 0，随后在本轮 cgroup 的部署阶段实际读取 19,185,664 B。两轮推理和
传输对账通过，整组峰值 756,973,568 B，限额失败为 0，回收本次运行的 86,140,901 B。
首次调用选择了缺结束 token 的旧夹具，停在 profile 准入；使用上一轮实际夹具后通过。
收据见 `cold-metrics-integration-ep2-final/`。

另用相同缩小权重的三种布局核对原生装配文件。在清理前，按 Provider、角色、工件摘要及模型清单摘要
匹配原生两轮准入记录，再复核已封存 entry 的数量、图的 SHA-256 和 sidecar 长度。
下列字节描述各角色实际生成并供 runner 使用的文件。设备读取增量仍由 cgroup 独立记录。

| 布局／角色 | 外置权重 B | 角色图 B | entry 数／字节 |
| --- | ---: | ---: | ---: |
| FULL | 15,745,024 | 3,812,215 | 1／3,812,258 |
| PP2 前段 | 7,880,704 | 1,947,703 | 1／1,945,426 |
| PP2 后段 | 7,864,320 | 1,871,997 | 1／1,869,750 |
| EP2 rank0 | 7,880,704 | 3,828,264 | 81／3,853,772 |
| EP2 rank1 | 7,880,704 | 3,754,457 | 79／3,781,031 |

替换两轮记录中 rank0 的准入工件摘要，检查在绑定 Provider 装配清单时拒绝。三种布局均正常退出并经
同一个收尾入口清理，共 288,868,839 B。日志与便携的 `artifact-footprint.json` 在
`runtime-files-probe-{full,pp2,ep2}/`。正式运行在同一位置采集。

同卷 source-cache 与 Provider 角色缓存实测会重复写入物料片段。对照 `origin/KVCache@8027f6c6` 的
Provider 装配与物料缓存路径，该分支没有同一片段缓存实现。`prepareNativeCanonicalOnnxRole` 仅在源与
角色缓存 `st_dev` 相同时跳过片段副本，逐范围、逐物料摘要及最终权重认证走原生路径。Waf 的四个相关用例
通过 73 项断言，覆盖文件范围、摘要错误和现有片段缓存。

缩小权重 EP2 使用相同工件和两轮输入对照。同卷副本从 23,323,732 B 降至 0，两 rank 权重和 entry 的
摘要与长度一致，均通过续轮与非强制退出检查。推理阶段设备写入从 119,738,368 B 降至 59,293,696 B，
墙钟 26.412／22.473 s，各自为一次运行。容量估算在 `same-volume-disk-estimate.json`，实测收据在
`same-volume-comparison-before/`、`same-volume-comparison-after/`。正式 35B 各阶段仍须实测。
同一生产库候选上复查了 Qwen3 FULL／PP 和真实双 Provider TP，以及 Wan CPU 的正确和数值失败用例。
本机旧 FULL／PP 与 Wan 测试二进制停在 ABI 动态链接检查；用 Waf 对同一候选重新链接后通过。

用同一个安装版 `MiniNdnFacility` 和拓扑核对两跳延迟。`tc` 显示 `netem 249us`，两方向各 12 个
ICMP 往返均返回，平均 1.277／1.195 ms，最小 1.079／1.109 ms。仅在本次隔离的路由器网络空间启用
IP 转发，4 个空间均自然退出。原始命令与结果见 `probe-two-provider-topology-rtt.py` 和
`two-provider-topology-rtt-qualified.log`。此前探针停在临时目录归属和 Mininet 命令参数检查，均未测得 RTT。

官方文件头提供的权重范围按编译后实际消费者复核。各角色的外置权重为 FULL `111,036,131,584 B`、
PP2 `76,015,350,912 + 35,020,780,672 B`、EP2 `78,823,876,864 + 76,774,938,880 B`。
这些数不含图内常量、session、激活及其他进程，用于复核正式运行前的物料预算。
实尺稀疏 EP2 的原生 catalog 校验在 25 分钟诊断时限结束，峰值 304,564 KiB RSS，无块设备读入，
退出码 124。保留 `real-extent-ep2-catalog.time`，使用安装版目录自身的两小时校验时限在同机 200 GB
cgroup 内复查。固定时限、退出码和资源边界均只描述稀疏结构探针。
复查在 2,107.678 s 完成，退出码 0，进程峰值 RSS `338,472 KiB`，无内存限额失败。正式大小的
111,036,131,864 B 稀疏 sidecar 通过原生 catalog 的范围与角色校验。目录有 240 个步骤，每 rank 各
92 个状态，目录 SHA-256 为 `f9bcb0eaea8578c1c7b402c53fa4e5a8837bee645b86ca4cec8f2e27a780055d`。
原始收据见 `real-extent-ep2-catalog-bounded2.*`。本次证据只覆盖实尺范围和目录结构。

从该图按冻结的两轮输入和八个 epoch 核算完整采集。单个 GDN recurrent 状态为 524,288 元素，最大
logits 为 `[14, 248320]`，共 3,476,480 元素。EP2 rank0 的两轮上限分别为 72,486,920／73,270,280
元素，rank1 为 68,265,480／69,048,840。按每元素 28 字节估算 JSON，每请求最高约 2.052 GB。
原诊断在复制前以 131,072 元素上限拒绝需要的真实张量，profile 的请求预算也只有 256 MiB。
正式采集采用上述实尺预算，逐项比较状态、logits、部分量与规约。[采集契约](../contracts/execution.md#当前调用链与改动)

同一 Waf 候选的 `Spec220OnnxReference` 通过 13 项、692 个断言。原生夹具用 ORT 生成
`[14, 248320]` 的 FP32 输出，旧上限须在首次写出前拒绝，新上限须保留全部 3,476,480 个值。
测试显式加载本次构建的 DI 库，避免默认 RPATH 先选择旧安装。实尺 EP2 结构目录可生成冻结
14-token 采集配置，17-token 反例以 `QWEN4_PROFILE_CAPTURE_LOGITS_EXTENT` 拒绝。

全局安装后的缩尺 EP2 以 `--capture partials` 走本机 MiniNDN。两轮请求从提交到完成分别为
5.423／2.737 s，包含启动与清理的执行阶段为 25.172 s。独立重放核对 2,120 个张量
（最大绝对误差 `9.08971e-7`）、6 个实际 token 和 3,200 次 top-8 选择。200 GB cgroup 峰值为
721,907,712 B，限额事件为 0，参与进程自然退出，独占运行目录已回收。配置 SHA-256
`7903a5c76c73042fd5215ee39aa3e861290f5f8a4f09d781b18a652b3086c78b` 与二进制／物料摘要记录在
`large-qwen4-capture-ep2-installed/`，该次 MiniNDN 证据使用缩尺权重。

上一个原生宽测候选在 731 项中通过 730 项。SmolLM2 目录恢复夹具把多个独立读取共用一个
绝对截止时间，首次失败为 `PREPARED_METADATA_DEADLINE`。对照 `origin/KVCache@8027f6c6`
与现有扩展覆盖后，修正为每次独立操作分别取得原有 10 秒预算。新候选定向用例的 392 个断言
全部通过。绑定本次构建的 DI 库、安装版 assembly worker 和冻结的 Qwen3-0.6B 权重后，原生宽测
731 项、11,829,321 个断言全部通过，耗时 14:22.14。二进制、库和物料摘要记录在
`large-qwen4-capture-wide-identities.txt`，库解析记录见 `large-qwen4-capture-wide-linkage.txt`。

宿主部署宽测两次各通过 1,010 项，分别有一个已有用例耗尽测试夹具的墙钟预算，首次边界为
`SIF_STAGE_TIMEOUT` 和 `DEPLOYMENT_TIMEOUT`。对照 `origin/KVCache@8027f6c6` 没有同名用例。
测试层隔离证明校验的时钟，staging 夹具等待真实 worker 启动后仍执行原有的短超时和退出检查。
复跑全部 1,011 项通过。安装版生产库上的 Qwen3 双 Provider TP 通过 122 个断言，Wan CPU 正向和
数值失败边界通过 6 个断言。对应日志以 `large-qwen4-capture-` 为前缀。

在相同缩尺 EP2 工件和两轮输入上复查进程内存证据。安装版的 rank0／rank1 在排空后分别报告
`279,187,456`／`276,475,904 B` 的 `VmHWM`，与两轮请求的 Provider 启动身份及非强制退出的 PID
一致。独立 cgroup 峰值为 `705,617,920 B`，限额事件为 0。两轮请求 5.473／3.000 s，执行阶段
24.177 s，2,120 个张量、6 个实际 token 与 3,200 次专家选择通过回放，独占目录已回收。
替换 rank1 的退出 PID 后收据被拒绝。原始摘要与检查结果位于 `provider-peak-ep2-installed/`。

### T01 正式权重制备

本机冻结修订 `849378c8db0d4537b7c6731738147378729d8920` 的 33 个 safetensors 分片
全部通过长度和 SHA-256 校验，文件合计 `113,646,722,552 B`。`shard-acquisition.log` 记录逐片
结果和正常结束标记。`ndnsf-spec275-full-prepare.service` 随后开始读取源缓存，使用 200 GB 限额和
块设备计数器。安装版制备工具、profile 和锁文件与当前源树一致。

同机 cgroup 收据加入 `cpuacct.usage` 起止差。用临时服务启动两个实际 CPU worker，进程计时合计
`140,004,254 ns`，同一 cgroup 内的两进程和编排合计 `245,636,671 ns`。探针收据在
`group-cpu-probe.qV0pWMWi/`。已启动的权重打包阶段仍用该阶段自己的 `/usr/bin/time -v` 收据，
后续阶段使用每次调用的 cgroup 收据。

权重打包、FULL 图编译与原生目录准入均以退出码 0 完成。三个阶段使用同一个 200 GB cgroup。

| 阶段 | 墙钟 s | CPU s | 整组累计内存高水位 B | 设备 `252:0` 读入 B |
| --- | ---: | ---: | ---: | ---: |
| 正式权重打包 | 942.035 | 628.080 | 162,550,247,424 | 123,556,003,840 |
| FULL 图编译 | 300.178 | 247.883 | 190,405,472,256 | 78,105,333,760 |
| FULL 原生目录准入 | 2,040.623 | 2,040.284 | 190,496,788,480 | 296,603,648 |

三个阶段的内存限额计数均为 0。设备计数没有将打包产生的缓冲写入归到该 cgroup，实际物料以文件长度和
摘要计。`weights-receipt.json` 记录 975 个 initializer、`111,036,131,864 B` 的权重 sidecar 及其
SHA-256 `0bfaf008c7f5119c938d48b6dcd39240d11b5a52c42af97065d17e2a915c74ee`。40 层 FULL 图的
92 组状态由图收据确认，`asset-manifest.json` 的 SHA-256 为
`da104128f38260773c209256e7dd2df8d19904158a219ec8ac1baf211ee39f26`。图资产以同一 inode 引用已打包权重。
安装版 `ndnsf-di-qwen4-catalog` 封存的 `catalog.json` SHA-256 为
`769c2be3a3c8027cc2b27fc3a9cf479f7ec73c5f1a8421233829d20e755bba37`，角色 `/Layer/Stage/0`
带 92 个状态输入。原始收据在 `formal-full/`。后续本机服务已读取目录并开始离线配置制备，
运行记录在 `formal-full-qualification/`，数值和会话验收仍需安装版 MiniNDN 与独立重放。

第一次正式 FULL 的离线部署制备以退出码 0 完成，墙钟 318.042 s、CPU 277.736 s，文件页清零后块设备
`252:0` 实际读入 `111,131,443,200 B`。配置检查通过且单 Provider 就绪。Requester 在 30.12 s 报
`PREPARATION_TIMEOUT`，错误归属 `preparation`，没有发出请求。失败阶段整组峰值 `111,608,963,072 B`，
限额事件为 0，受管进程均自然退出。首轮原始收据保留在 `formal-full-qualification.attempt-1/`。

源物料准备误用了 `bootstrap_ms`。对照 `origin/KVCache@8027f6c6` 的 `DI_NativeRequester` 与
`run_spec212_kv_continuation.py` 后，恢复已有 `preparation_timeout_ms` 语义，并接通本机 profile 的投影。
原配置中此字段可省略。42 项宿主制备测试通过。以安装版缩尺 EP2 验证单独配置 1 ms 时拒绝并排空，
在 120,000 ms 下两轮分别为 5.579／2.985 s，2,120 个张量和 6 个 token 通过 FULL 重放，整组峰值
`719,470,592 B`，限额事件为 0。收据位于 `requester-preparation-bound-{negative,positive}/`。
正式重跑复用同一已校验物料和输入，源准备独立设为 3,600 s，Runtime 启动保留 30 s，每轮请求保留
1,800 s，内存限额仍为 200 GB。PP2、EP2 与计时监督任务继续等待正式 FULL 通过。

第二次正式 FULL 通过部署准入。Requester 源物料准备完成后发出 Request，Provider 发出 ACK，
Requester 发布 Selection。Provider 使用已绑定的本机 RANGE 路径，在 Selection 后 1,443.391 s
以 `DI_CANONICAL_MATERIAL_BUDGET_EXCEEDED` 结束装配，spool 已写入 `110,203,917,683 B`。
现场清单 `11,123,979 B`、收据 `54,848,959 B`，解析预留为 `966,575,176 B`。
收据列出 108,824 个独立物料对象，共 `111,036,487,027 B`，加预留需要 `112,003,062,203 B`。
原目录只给出 `111,170,785,969 B`。Requester 最终报终端事件超时并自行退出，其余 7 个受管服务
进程以 0 退出。清理未强制终止进程，spool 经擦除回收。整组高水位 `198,176,395,264 B`，
200 GB 限额事件为 0。推理阶段墙钟 4,145.655 s、组 CPU 3,787.048 s，收据与旧目录存于
`formal-full-qualification.attempt-2/`。

对照 `origin/KVCache@8027f6c6` 的累积预算和物料边界测试，保留 Provider 计费逻辑。
修正 `ndnsf-di-qwen4-catalog`，按清单和收据各 64 MiB 发布上限调用共享解析预留函数。
Waf 构建并安装新版生成器，安装入口 SHA-256 为
`719faf629df262bf9adf306915f90eb7cf38cbf8693bed39c87a56f21601f716`。
缩尺 FULL、PP2、EP2 重封存仅改变装配限额。两个原生物料边界用例通过 284 次断言。
以重封存 EP2 走安装版 `ndnsf-di cluster up --config … --timeout 200`，两轮请求分别为
5.416／3.151 s。独立 FULL 重放核对 6 个 token、2,120 个张量和 3,200 个 top-8 路由选择，
张量最大绝对差 `9.08971e-7`。整组高水位 `748,777,472 B`、限额事件 0，9 个受管进程
自然退出，回收运行目录。验证在 `catalog-material-budget-check/`，复用正式权重重新准入 FULL
后启动正式两轮验证，正式单轮请求设为 3,300 s，启动、准备和内存限额分别仍为 30 s、3,600 s、
200 GB。
先用重封存的 EP2 缩尺资产走安装版 renderer 和 `ndnsf-di cluster check` 复核这组正式时限。
确认 Requester 启动、准备、请求和两个 Provider 的装配超时投影正确，会话保留与 Authority grant
均为 3,600 s。配置准入收据在 `catalog-material-budget-check/formal-timeouts-probe/`，临时根目录已回收。
用正式 FULL 图的 92 个状态端口、40 个单 rank 部分量端口和冻结输入核对诊断采集预算。
最大单张量为 prefill logits 的 3,476,480 个元素。以每元素 28 B 和每请求 16 MiB 元数据
估算 JSON 上界，第二轮 EP2 rank0 的状态、logits 和全部部分量合计 2,068,345,056 B，
低于 2 GiB 单请求上限。两轮合计 4,114,756,032 B，低于 4 GiB 每 Provider 上限。
这是按图形状计算的预算核对，实际写入量和回放资源仍由正式运行测量。
逐轮计算保存在 `catalog-material-budget-check/official-capture-sizing.json`。

安装版新版 `ndnsf-di-qwen4-catalog` 重新封存了同一正式 FULL 图和权重。新版目录只改变
装配上限，取值 `112,647,180,977 B`，目录 SHA-256 为
`0ddcff6903df08b2cc1174cab99d567fce22ce0c00fe7e8cada3db468ec526e4`。
准入以退出码 0 完成，墙钟 2,051.433 s、组 CPU 2,046.168 s，整组峰值 `28,442,984,448 B`，
限额事件 0，块设备 `252:0` 读取 `28,166,041,600 B`。当次读取可复用已有文件页，
以块设备读量和整组页计费为准。原始收据在 `catalog-material-budget-check/formal-full-catalog.resources.json`。
正式资格运行已用新目录生成 profile，部署制备在 `ndnsf-spec275-full-cpu.service` 下启动。
第三次运行的离线制备通过，墙钟 299.874 s、组 CPU 253.939 s，块设备读取
`111,036,141,568 B`。安装版 Requester 发出 Request，Provider 返回 ACK，并在 Selection 后
约 1,363 s 完成对所有选中物料的逐块准入，spool 长度 `111,036,487,027 B` 与收据完全一致，
随后开始写入角色外置权重。现场 cgroup 计费高水位为 `200,000,135,168 B`，其中采样时
文件页约 198.1 GB、匿名 RSS 约 1.03 GB，OOM kill 为 0。实际高水位和时限仍待终态收据，
该观测只确认通过原来的物料预算失败边界。
该峰值比 200 GB 判据高 `135,168 B`。保留第三次运行以获取角色装配和数值证据，同时停止尚未
开始执行的 PP2／EP2 和计时等待器。后续正式运行的 cgroup 控制上限预留 64 MiB，
仍以 `200,000,000,000 B` 为实测峰值判据。宿主测量器新增 `--peak-budget`，
保留子进程退出码和原始峰值。用两个 128 MiB 本机 cgroup 验证测量器在峰值
`34,922,496 B` 时通过 `134,217,728 B` 判据，在峰值 `34,983,936 B` 时拒绝
`16,777,216 B` 判据。两次子进程均以 0 退出，原始收据在
`catalog-material-budget-check/peak-budget-probe/`。

第三次运行在首轮精确请求时限 3,300 s 到达时超时。Provider 已生成
`110,977,482,752 B` 的角色 sidecar，并校验了整文件。请求到期时仍在擦除
`111,036,487,027 B` 的临时 spool，未创建 ONNX 会话。擦除返回后 Provider 在 Selection 后
3,375.685 s 报 `DI_NATIVE_ASSEMBLY_TIMEOUT: request expired`。两个服务分别以 1 和 2 退出，
其余受管服务以 0 退出，无强制终止。推理阶段墙钟 5,676.727 s、组 CPU 5,357.632 s，
虚拟块设备读取 `222,006,579,200 B`。最终峰值 `200,000,135,168 B`，OOM kill 为 0。
结果和进程退出收据保留在 `formal-full-qualification.attempt-3/`。Provider 的 125 s
停机等待在角色 sidecar 擦除完成前到期，旧 staging 残留 `110,977,482,752 B` 文件。
对照 `origin/KVCache@8027f6c6`，该分支会在期限后继续无界等待。本机复验沿用受管停机的
有界协议。长时限的本机缓存装配允许 605 s 排空，Provider 把含后续缓存排空的 615 s
通过原生 readiness 回报给宿主。后续复验使用同卷范围直读，保留整文件、单段以及物料化读入时的
摘要校验。`origin/KVCache` 没有对应的本机文件物料实现。

Waf 编译和安装新版 DI 库与 Provider。原生文件范围、单物料预算和 bundle 消费三例
共通过 323 个断言，含错前缀、超范围预算、损坏文件及旧 RANGE 名称。
安装版缩尺 EP2 在 `199,932,891,136 B` 控制上限下完成部分量和 SUM 两组两轮校验。
部分量组核对 3,200 个专家选择。SUM 组在 Provider 日志观测到 rank0／rank1
分别准入 972／963 个源文件范围，两个 Provider 均报告 615,000 ms 的受管停机窗口。
SUM 组核对 6 个 token、2,120 个张量，最大绝对差 `9.08971e-7`，运行整组峰值
`747,388,928 B`，所有进程自然退出，回收运行目录。原始记录在
`direct-local-ranges-ep2{,-sums}/`。部分量组的专家日志过滤了物料准入行，
因此以 SUM 组确认直读路径。
第三次运行的独占 staging sidecar 已在进程停止后覆零并删除，原始日志保留。
磁盘可用空间恢复到 353 GiB，清理收据位于 `formal-full-qualification.attempt-3/staging-cleanup.log`。
第四次正式 FULL 校验安装版 Requester、Provider、DI 库、custom-op 和正式目录摘要后启动。
本次实际 cgroup 控制上限为 `199,932,891,136 B`，源工件与冻结输入沿用同一版本。
第四次运行完成正式 Request、ACK 和 Selection。Provider 日志确认直接验证 106,307 个文件范围，
共 `111,036,131,584 B`。临时 spool 仅含其它物料，共 `355,443 B`。
两者合计与第三次的 `111,036,487,027 B` 一致。Selection 至最后一个已验证范围为 474.779 s。
该阶段整组峰值 `112,533,807,104 B`，限额事件及 OOM kill 均为 0。角色 sidecar、会话及最终峰值
仍待本次后续阶段。现有宿主停机测试的 8 个定向用例通过，覆盖原生时限录入、拒绝非法时限及
操作员等待；收据位于 `direct-local-ranges-regression/managed-stop.log`。
第四次正式 FULL 完成角色装配和首轮 CPU 推理，实际生成 `[760, 1156, 1066]` 并提交前缀长度
17 的 checkpoint。首轮从请求提交至首 token 为 2,238.965 s，至完成为 2,268.722 s。
第二轮收到 ACK 后，在 `ACK_CLOSED` 报 `DI_NATIVE_CONVERSATION_RETENTION_SHORTER_THAN_REQUEST`，
未执行第二轮。提交时会话只剩约 1,329 s，先前仍给第二轮 3,300 s 的请求期限。
整个推理进程组实测高水位 `199,933,026,304 B`，峰值判据通过，Provider 以 0 退出，
8 个受管进程均未被强制终止。原始收据在 `formal-full-qualification.attempt-4/`。
对照 `origin/KVCache@8027f6c6`，该分支有相同的计划拒绝且尚未在请求提交时缩短时限。
修正在原生提交处约束期限，保留原有计划与 grant 检查。
Waf 的 `PreparedConversationCommitsTwoNativeTurns` 通过 41 个断言，覆盖续轮使用原保留期前
1 ms 的 wire 期限，以及剩余时间小于 ACK 窗口时的发送前拒绝。安装版缩尺 EP2 配置 60 s 的
请求上限和 61 s 的会话保留期。首轮用 5.316 s，第二轮用 2.932 s，两轮接续和 2,120 个张量
通过核对，9 个受管进程自然退出。收据位于 `retention-deadline-ep2/`。
用同一正式 BF16 图和冻结输入，以独立 CPU ORT 全历史重放得到两轮 token
`[760, 1156, 1066]` 和 `[760, 1156, 579]`。第一轮与实际 Provider 输出一致。
参考运行耗时 538.613 s，整组峰值 `19,120,885,760 B`，收据位于
`official-full-independent-token-reference/`。该重放只核对 token，完整推理仍需两轮张量与状态证据。
第四次运行的旧角色 sidecar 已回收，保留首轮 checkpoint、输出和采集。

兼容性检查发现旧 Qwen3 PP 目录省略 `publication` 时，renderer 对 `stored_part_material_bytes` 的读取
会提前失败。对照 `origin/KVCache@8027f6c6`，该分支没有对应的部署入口。当前实现只沿用目录实际声明的
物料选项。安装版 Qwen3 PP 已通过配置和演员准入。当前候选的 Qwen3 真权重 FULL 重放通过
11,600,029 次断言，真实双 Provider TP 用例通过 122 次断言，PP 两段独立图对照通过 1,357 次断言，
安装版 Wan CPU 独立精确及数值失败用例通过 6 次断言。最终宿主部署套件 1,007 项通过。

Qwen3 0.6B INT4 PP 在安装版 MiniNDN 上完成两轮，各提交 32 个输入 token 并生成 3 个 token，
同角色接续后前缀长度为 35／70。用 `multiturn-oracle --require-fixed-role-conversation 32 3 --model-reference`
核对真实 PP 生成和未切分 CPU ORT 参考，两轮 token 一致，checkpoint 认证通过。首次调用误用了 Toy 的
两 token 输入预算，纠正验收命令后复用同次运行证据。Requester 进程 wall 320.176 s，10 个进程自然退出，
清理 4,135,509,415 B。证据在 `results/spec275-official-source.y6v4Serv/dense-qwen-pp-final/`。
真实 Qwen4 的固定 fixture 两轮各有 14 个输入 token，生成上限为 3，按该范围执行验收。

同卷直读变更安装后，使用当前安装的 DI 库复跑 Qwen3 真权重 FULL、PP、双 Provider 的 TP
定向原生用例，以及安装版 Wan CPU 独立精确和数值失败用例。FULL／PP／TP 分别通过
11,600,029／1,357／122 个断言，Wan 两例共通过 6 个断言。TP 首次因夹具环境变量未设，
在 bootstrap 后停止。按冻结 manifest 核对图、权重和源模型大小及摘要后，传入同一夹具通过。
收据在 `direct-local-ranges-regression/`。
