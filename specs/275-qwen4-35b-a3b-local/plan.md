# Spec 275 · 实施计划

## 决策与证据

| 问题 | 结论 |
| --- | --- |
| 权重与执行 | 采用官方 `Qwen/Qwen4-35B-A3B@849378c8db0d4537b7c6731738147378729d8920` 的 BF16 文本主干，以 ONNX 外置物料保存原权重。计算使用本机 ORT 1.26.0 的 `CPUExecutionProvider` 与 FP32 小工作区。宿主是 Xeon W-2295，暴露 AVX-512 VNNI，未暴露 AVX-512 BF16。 |
| 基线与算子验证 | 安装版单 Provider FULL 是 PP／EP 的全量基线，独立 C++ 小夹具检验模型语义。先用 CPU 小图证明 QSA、PLE、Gated DeltaNet 及 MoE 端口。标准算子无法满足语义或预算时，按首个失败边界补最小的 NDNSF C++ CPU 自定义算子，继续使用同一 ONNX runner。 |

模型与版本依据。[Qwen 配置](https://huggingface.co/Qwen/Qwen4-35B-A3B/blob/849378c8db0d4537b7c6731738147378729d8920/config.json) ·
[官方权重索引](https://huggingface.co/Qwen/Qwen4-35B-A3B/blob/849378c8db0d4537b7c6731738147378729d8920/model.safetensors.index.json) ·
[Transformers 模型接入](https://github.com/huggingface/transformers/pull/51678) ·
[ONNX 外置物料](https://onnx.ai/onnx/repo-docs/ExternalData.html) ·
[ORT 算子支持表](https://onnxruntime.ai/docs/reference/operators/OperatorKernels.html)

## 主机内存预算

对冻结修订的 33 个 safetensors 文件用 HTTP Range 读取头部，以 `data_offsets` 逐张量求和。
全部张量为 113,646,523,896 B，与索引一致。文本集合取 `model.language_model.*` 和 `lm_head.weight`，
保留 BF16 权重和原有整型元数据。PLE 表占 40,960,917,504 B，routed expert 的 gate/up/down 占
64,424,509,440 B。下表为张量净字节数，GB 按十进制计。

| 布局 | 同机权重账面量 | 计入的副本 |
| --- | ---: | --- |
| FULL | 111,036,131,864 B，111.04 GB | 一个完整文本主干。 |
| PP2 | 76,015,351,192 B ＋ 35,020,780,672 B，合计 111.04 GB | 首段含 PLE、embedding 和前 20 层，尾段含其余层和词表头。 |
| EP2 | 至多 157,647,754,288 B，157.65 GB | 256 个 routed experts 各 rank 一半；PLE、HC、attention、router 和词表头按两份计。实际只由 egress 装载词表头，共享文件页可能进一步降低物理占用。 |

本机实读 282.94 GB 总 RAM、275.25 GB 可用、14 个逻辑 CPU、无 swap，仓库盘余约 576 GiB。
采用 **200,000,000,000 B** 作为每次制备或同机整组运行的峰值预算。按 EP2 保守权重账面量余
42.35 GB 给会话、运行时和额外物料副本。真实资格运行先限制总序列为 256 token，含两轮
提示、模板和生成。权重始终按角色闭包及已使用的专家或 PLE 行供数。整份文本权重若全量展开成 FP32，
仅权重就约 222.07 GB，超出预算。

制备和推理先后执行。制备按张量分块写出外置文件并核对摘要。分别在冷启动、两轮连续推理和释放阶段
记录整个进程组高水位。使用 cgroup 内存峰值和匿名／文件页统计，并记录宿主可用内存，避免重复计算
共享文件页。检查 ORT 初始化、常量折叠／预打包、文件页、转码工作区、会话状态及 MiniNDN 设施进程；
任一布局的峰值越界，先修正 ONNX 物料或会话驻留，再进行当批验收。


**Strata/Qwen4 社区证据摘要。** 外部 PR 的 Q8 报告为 38.8 GiB trunk + 20.48 GB FP8 PLE，
可在 3×32 GB GPU 上运行；另一个 16 GB Radeon VII 报告用 IQ3_XXS、126 GiB host RAM；
它们证明 Qwen4 的 trunk/PLE 分离和专家物料可独立供数，但都是 GGUF/CUDA 结果，不能证明
本机 14 核 CPU ONNX 的时延、BF16 kernel 支持或 oracle 等价。Strata 的 MTP/DFlash2 和
q4_lite 不进入本 Spec。

## 分布式后端对照

- llama.cpp RPC 把远程节点注册为 GGML 设备。主进程调度图，后端负责张量拷贝和远端图执行。
  公共头文件能导出选定层的输入，并提供 NextN 专用状态缓冲；通用 decoder 主干的层段入口仍需
  在后端或模型图内定义。直接使用 RPC 会把节点间的图执行和张量搬运交给 GGML。
  [RPC 文档](https://github.com/ggml-org/llama.cpp/blob/master/tools/rpc/README.md) ·
  [公开接口](https://github.com/ggml-org/llama.cpp/blob/74e7f44650e264c311e777cd894e24f9847dc050/include/llama.h)
- prima.cpp 在 llama.cpp 的内部执行循环中接收张量、设置子图输入并执行本地层段。其环形 PP
  还让权重预读与计算交叠，适用于 SSD 等待占比高的配置。vLLM 的 PP 同样让阶段直接消费中间状态，
  其 Llama 实现通过 `IntermediateTensors` 交接 `hidden_states` 与 `residual`。
  [prima.cpp 执行循环](https://github.com/OpenCPIL/prima.cpp/blob/main/src/llama.cpp#L18501-L18525) ·
  [prima.cpp 论文](https://arxiv.org/abs/2504.08791) ·
  [vLLM 模型实现](https://github.com/vllm-project/vllm/blob/main/vllm/model_executor/models/llama.py#L413-L445)
- Spec 275 沿用显式 ONNX 子图 I/O。PP 由下游 Provider 获取上游激活，EP 由 Provider 交换部分量，
  按现有 `SUM` 准入和规约。先分开测量物料读等待、部分量在 `SUM` 入口的就绪情况及后端计算，
  以决定有界权重预读和现有张量预取的优化优先级。
- **Strata/Qwen4 外部审计**：Strata 的 Qwen4 路径把 trunk 与 PLE 分开打包，Q8 trunk
  约 38.8 GiB，支持 3×32 GB GPU、16 GB IQ3 以及 Q4_lite 的 GPU 运行；这验证了
  “专家/PLE 分物料、会话缓存和按请求预取”的方向，但它的 GGUF/CUDA engine 不能在本机
  CPU ONNX 路径复用。Strata 的专家聚合、PLE 分行和 prompt chunk 只作为设计参照；本 Spec
  的数值参考仍由同源 BF16 权重的 FULL ONNX CPU 生成，不能拿 Strata 的 GPU 输出当 oracle。
  [Strata QWEN36 文档](https://github.com/Niko1221/Strata/blob/781d7d55abe30e99eb9394a8601f68536cf99f6c/docs/QWEN36.md) ·
  [Qwen4 支持 PR #7798](https://github.com/Niko1221/Strata/pull/7798) ·
  [Qwen4 3×32 GB 社区基准 #7799](https://github.com/Niko1221/Strata/pull/7799) ·
  [16 GB Radeon VII 社区基准 #7800](https://github.com/Niko1221/Strata/pull/7800)

## 执行顺序与批次

0. **T00 · Toy 合同与两轮会话。** 先建立**层结构同构**的 Qwen4-toy：**40 层**
   （每 4 层一个 QSA、其余 GDN；第 1 层 PLE）、四流 HC、256 experts/top-8、
   hidden 64、head_dim 8、词表 256、PLE 表 1,024 行；PP 仍用 cut20，EP 仍把
   256 experts 分为 128+128。用同一组 C++ 算子验证 FULL、PP2、EP2 和两轮 lineage。
   Toy 用独立构造权重和参考计算，不写进 35B 物料，不用性能数据代替全量验收。
   Toy 通过后才进入 T01 的全量权重/ONNX。
1. **T01 · 物料与 CPU FULL。** 先验证 ONNX CPU 的 PLE、QSA、recurrent 状态与两个专家部分量的端口。
   按探针结果冻结所选 BF16 权重的 ONNX 工件、算子版本与 token。用独立小夹具核对局部语义，再让单 Provider 运行 40 层
   两轮会话，保留 logits、状态、切点和内存高水位。转换与运行分时执行，完整权重保留一份只读基准。
   采用外置权重及分块制备，检查 ORT 装载或预打包是否形成模型级副本。
2. **T02 · PP 和会话。** 从 T01 已验收的工件生成角色闭包，建立 cut20 的激活与终端反馈。
   在已安装入口证实第二用户轮接续各自状态。再进行 PP2 短会话资格，拿到先失败边界和正常关闭证据。
3. **T03 · EP 和会话。** 沿已有 V3 step path 实施 rank 切片、部分量发布和规约，按 rank 核对事务。
   小模型强制覆盖缺失和错误贡献、重复消费与重试。最后真模型 EP2 测两轮，并完成 Dense 回归和
   FULL/PP2/EP2 对照。EP 多出 rank 部分量和逐层 SUM 两项验收。

每批把同一行为的 C++ 代码、登记、回归和宿主配置改动合并验证。具体符号和断点见
[执行契约](contracts/execution.md)。Waf 使用维护中的配置与安装目标。产品检查运行安装版的
`ndnsf-di cluster up --config` 及其实际角色。MiniNDN 走 `MiniNdnFacility`，用仓库
`Experiments/Topology/spec270-wired-star.conf` 为拓扑参考，为参与者配置独立身份、Face、进程和工作区。
以 1 Gbit/s、每条接入链路 0.25 ms 为配置目标，实测两角色 RTT 并保留参数与拓扑。给 NFD 及宿主
留核，三种布局固定同一 Provider 线程总预算，首选 FULL 8 线程、PP2/EP2 各角色 4 线程。
先用短文本和小上下文冻结一个可覆盖两条注意力分支的序列，小夹具另用缩小的 QSA 预算触发稀疏筛选。

## Toy 里程碑

| 项 | Toy 设置 | 验证 |
| --- | --- | --- |
| 层 | 40 层，按 35B 的 `layer_types` 序列（10 full + 30 linear） | 两种注意力路径、完整层级状态。 |
| hidden / streams | 64 / 4 | HC mix、四流输出。 |
| experts / topK | 256 / 8 | 与 35B 相同的稀疏路由和 expert 轴。 |
| PLE | 第 1 层，ngram3、8 heads/order、head_dim 8、1,024 行 | ngram id、gather、norm/gate/conv。 |
| GDN | key/value heads 4/8，key/value dim 4 | conv、beta/g、delta step、chunked prefill。 |
| QSA | 8 Q heads、1 KV head、head_dim 8、block 4 | block selection、RoPE、mask。 |
| 词表 | 256 | 输出/采样和 lineage。 |
| 布局 | FULL；PP2 cut20；EP2 256→128+128 | 同一 toy 权重、两轮请求。 |

Toy 参考由独立小张量计算式生成；允许的误差在进入 35B 前冻结。Toy 的 FULL 输出是
PP2/EP2 的唯一参考，不能拿历史 full 35B 数据替代。

## 验证顺序

- 原生单元和集成用例加入拥有者的 Waf target 及 `tests/check-profiles.json`。检查工件元数据与
  物料范围、错误资源和状态、实际算子独立对照，再验证安装后的入口。文件读取与 shape/parser
  边界适用 ASan/UBSan，新增异步队列只有实际引入时才加 TSan。审查错摘要、错角色、失败后退出。
- 正确性采集用 C++ 记录 FULL、PP 和 EP 的每步词元、logits、路由、截面和状态，并独立比较。
  固定同源 BF16 权重、CPU 算子设置、输入 token、模板、前缀/后缀、停止、位置和上下文。容差依据
  已通过的小张量数值对照及正常舍入范围，在分布式资格前锁定。禁止用已看到的分布式差异反向放宽。
- 正确性抓取与正式计时使用不同 run ID。正式计时用相同权重、输入、核分配和网络拓扑跑正常输出，
  外部记录 wall time。分开记录载入、首 token 和 decode；另用诊断运行获取等待、序列化、分块、
  验签、SUM、后端和 OS 读量。每次结束须验证角色退出、租约释放和清理。小模型结果保留其原环境口径。

## 设计复审结果

三种布局共享一份权重与一套 CPU 算子。APPEND、EP SUM 和端口/物料身份都落在现有控制链。
现有 dense ONNX TP 模板不能表达 Qwen4 的端口和状态，复用通用角色计划、文件验证、执行与会话。
主要待证实的是 CPU 小图、按需 FP32 展开和 ORT 会话的组合峰值，以及 Qwen4 状态接续。
当前证据覆盖选定权重的容量核算、安装头文件和静态调用链。
