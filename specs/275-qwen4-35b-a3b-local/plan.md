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
正式复验将 cgroup 控制上限设为 `199,932,891,136 B`，在 200 GB 实测判据下预留 64 MiB。
本机曾在控制上限设为 200 GB 时记录到略高于该值的计费峰值。测量器保留原始峰值，
任一阶段实测超出 200 GB 时该次验证失败。下一布局在上游通过实测峰值检查后启动。

磁盘预算按布局串行计算。本机封存后的各布局图用硬链接引用同一份 111.04 GB 权重；Requester 的 source-cache
也复用该 inode。若 source-cache 和角色缓存同卷，Provider 验证并持有与收据绑定的同一源文件，
直接用已验证的范围装配角色 sidecar。其余物料仍走临时文件。EP2 的磁盘预算按两份角色装配与全部
临时文件同时存在的回退路径约 311.20 GB
估算。按当前剩余下载、共享权重和 4 GiB 运行余量估算，最重阶段还可留下约 57.0 GB 可用空间。
正确性运行的两个 rank 完整采集最多另占 8 GiB。精确峰值须由正式运行核实。每次运行结束后回收独占
目录，再启动下一种布局。

**Strata/Qwen4 社区证据摘要。** 外部 PR 的 Q8 报告为 38.8 GiB trunk + 20.48 GB FP8 PLE，
可在 3×32 GB GPU 上运行；另一个 16 GB Radeon VII 报告用 IQ3_XXS、126 GiB host RAM；
它们证明 Qwen4 的 trunk/PLE 分离和专家物料可独立供数，但都是 GGUF/CUDA 结果，不能证明
本机 14 核 CPU ONNX 的时延、BF16 kernel 支持或 oracle 等价。Strata 的 MTP/DFlash2 和
q4_lite 不进入本 Spec。

## MoE 框架对照

| 框架 | MoE 路径 | 本 Spec 的取舍 |
| --- | --- | --- |
| [vLLM](https://docs.vllm.ai/en/stable/serving/expert_parallel_deployment/) | 完整专家分布在 EP ranks。常规后端用 all-gather/reduce-scatter，另有针对 prefill 和 decode 的 DeepEP 后端。EPLB 根据路由负载迁移或复制专家。 | 借鉴专家范围与执行/收发解耦。我们两个 rank 消费同一批 token，已有部分量 SUM 足够。先固定专家归属，记录每层各 rank 的 token-expert 命中和空 rank 次数。 |
| [SGLang](https://github.com/sgl-project/sglang/blob/main/docs/docs/advanced_features/expert_parallelism.mdx) · [DeepEP](https://github.com/deepseek-ai/DeepEP) | 按路由分发 token，按专家分组算 GEMM，再把结果合回 token。Prefill 偏吞吐，decode 偏延迟；共享专家计算可与通信重叠。SGLang 也有基于归约的 EP 路径。 | 当前 CPU 算子对每个 token 只读取本 rank 命中的权重。按专家聚合 prefill token 与重叠 shared expert 都留待真实计算和 `SUM` 等待数据支持后再评估。 |
| [DeepSpeed-MoE](https://www.deepspeed.ai/tutorials/mixture-of-experts-inference/) | 专家按 EP 分配，专家内切片和非专家层的 TP 可按部署需要另行组合。 | 为 Qwen4 选择完整专家的静态 EP2。专家内 TP、动态 all-to-all 和 EP＋PP 留待本次资格之后按实测收益决定。 |
| [Strata](https://github.com/Niko1221/Strata/blob/781d7d55abe30e99eb9394a8601f68536cf99f6c/docs/QWEN36.md) · [Qwen4 社区实现](https://github.com/Niko1221/Strata/pull/7798) | 借助按专家聚合、RAM/设备分级驻留、trunk/PLE 分离供数降低大权重搬运。 | 在 ONNX CPU 同样按已选专家和 PLE 行供数。保留原 BF16 权重和全部 top-8，使用同权重 CPU FULL 比较。 |

EP2 是本地 MoE 分布式功能的验收路径。它节省每个 rank 的专家权重，占用重复 trunk 和逐层归约。
按当前协议，每个 decode token 的两个方向合计有 640 KiB 部分量和 40 次逻辑 SUM。分别测量
专家读量及计算、SUM 数据就绪/等待、状态驻留和实际 wire bytes，再与 PP2、FULL 比较。
将动态重放置、专家复制和新通信协议留给有失衡或通信瓶颈证据的后续工作。

## 执行顺序与批次

0. **T00 · Toy 合同与两轮会话。** 先建立**层结构同构**的 Qwen4-toy：**40 层**
   （每 4 层一个 QSA、其余 GDN；第 1 层 PLE）、四流 HC、256 experts/top-8、
   hidden 64、head_dim 8、词表 256、PLE 表 1,024 行；PP 仍用 cut20，EP 仍把
   256 experts 分为 128+128。用同一组 C++ 算子验证 FULL、PP2、EP2 和两轮 lineage。
   从 [T00 当前入口](tasks.md#t00--toy-合同与两轮会话)开始。用已有局部 BF16 和 QSA mask
   推进有状态角色计划、连线和本机配置。在同一个候选上由实际 Provider
   跑出三种布局的两轮结果、状态和错误拒绝。Toy 通过后才做 T01 的完整 ONNX 制备及资格运行。
1. **T01 · 物料与 CPU FULL。** 核对本机 BF16 源缓存的完整性，验证 PLE、QSA、recurrent
   状态与两个专家部分量的端口。
   按探针结果冻结所选 BF16 权重的 ONNX 工件、算子版本与 token。用独立小夹具核对局部语义，再让单 Provider 运行 40 层
   两轮会话，保留 logits、状态、切点和内存高水位。转换与运行分时执行，完整权重保留一份只读基准。
   采用外置权重及分块制备，检查 ORT 装载或预打包是否形成模型级副本。
   正式目录用图和权重的文件闭包计算 `maxSourceBytes`。计算 `maxAssembledBytes` 时再加上
   Provider 对物料清单和收据的联合解析预留，两个对象各按发布上限 64 MiB 预算。
   现有 `ProviderArtifactCache` 冷装配要预留两者之和再加 65,536 B，故在 profile 设置
   `artifactCacheMaxMiB` 覆盖该预留。用同机可用磁盘核对运行根目录与装配 spool 的重叠量，
   另用进程组高水位验收 200 GB 运行内存预算。正式两轮 profile 将 Requester 启动、源物料准备与推理请求
   上限分别为 30、3,600、3,300 秒。源物料准备预算参考正式目录准入的 2,041 秒实测，并覆盖冷启动的额外读入。
   Provider 在读取约 110 GB 物料时已用 1,443 秒。新的请求时限为余下物料、装配文件校验、
   ORT 初始化和推理留出时间。每次提交会话请求时，实际期限还受会话剩余保留期约束。
   MiniNDN 的 10,200 秒运行时限
   包括一次源物料准备和两轮请求。
2. **T02 · PP 和会话。** 从 T01 已验收的工件生成角色闭包，建立 cut20 的激活与终端反馈。
   在已安装入口证实第二用户轮接续各自状态。再进行 PP2 短会话资格，拿到先失败边界和正常关闭证据。
3. **T03 · EP 和会话。** 按 T00 的同一角色契约，从 T01 的完整工件派生 35B 两个 rank 的实际
   权重视图，测两轮 EP2、真实有数据的层及零贡献的语义。完成 dense 回归和 FULL／PP2／EP2
   对照。记录每 rank 峰值、整个进程组峰值和专家负载偏斜。

队列在上游完成并通过检查后立即接续。封存任务最长等下载 6 小时，并有 9,000 秒制备预算。由此给
FULL、PP2／EP2 对照、正式计时的依赖等待窗口分别留出 9、14、34 小时，覆盖其上游可能使用的时限。
各自的工作期限及内存约束从实际启动时计算。

每批把同一行为的 C++ 代码、登记、回归和宿主配置改动合并验证。具体符号和断点见
[执行契约](contracts/execution.md)。Waf 使用维护中的配置与安装目标。产品检查运行安装版的
`ndnsf-di cluster up --config` 及其实际角色。MiniNDN 走 `MiniNdnFacility`，用仓库
`Experiments/Topology/spec270-wired-star.conf` 为拓扑参考，为参与者配置独立身份、Face、进程和工作区。
用现有宿主配置生成入口制备 `ndnsf-di-deployment-v1` 和各角色本机配置，`cluster check`
先检查该产物。Toy 的 ONNX、物料、tokenizer、参考数据和信任材料都由仓库输入本机生成；
测试信任锚、Authority 和 source-cache 也在同一工作区。35B 使用已准备的本机缓存，历史
Tiger／PyTorch 结果只作为归档参考。
以 1 Gbit/s、每条接入链路 0.25 ms 为配置目标，记录双向两跳 ICMP RTT 和生效的 qdisc 参数。
实际推理的数据交付时延从原生的请求和准入统计读取。给 NFD 及宿主
留核，三种布局固定同一 Provider 核心配额。正式计时采用两个独立物理核对应的逻辑 CPU，FULL
使用两核配额，PP2/EP2 各 Provider 固定一核，Requester 共用同一第三核配置。每个 ORT CALL
当前维持单线程，记录配置配额与实际进程 CPU，避免把 CPU affinity 的核数当作算子并行度。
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
  由 `--provider-cpus` 配置角色配额，`cluster up --cpu-placement` 验证实际进程 affinity。
  保留常规 Requester 时间戳。分开记录载入、首 token 和 decode。按阶段采集同一 cgroup 的 CPU 时间、内存峰值和块设备
  读写增量，记录实际设备及页缓存。每次部署前只清理该轮已封存权重 sidecar 的文件页，用 `fincore`
  核对零驻留，随后由本轮进程组读取和记账。虚拟块设备的计数只代表宿主可见 I/O。用两侧原生收据按 epoch 和
  完整 Data 名称核对跨角色的 tensor／wire 字节，只在接收端准入时计一次。诊断收据分解等待、序列化、分块、
  验签、SUM 和后端时间；有重叠的区间按各自边界报告。清理前用 `check_qwen4_artifact_footprint.py`
  把实际生成的角色图、entry 和权重文件与两轮原生准入绑定，记下文件字节。正确性和计时运行均保留
  Requester 实际生成的 token IDs，用 `check_qwen4_generation.py` 按轮核对 FULL 全历史重放。
  Provider 排空后读取本进程 `VmHWM`，由 `check_qwen4_local_transfers.py --cluster-report`
  对照角色请求、启动身份及正常退出的 PID，分别记录各角色的 RSS 高水位。整组内存验收读取 cgroup 的
  高水位，保留共享页和设施进程的实际计费口径。
  每次结束须验证角色退出、租约释放和清理。

## 设计复审结果

三种布局共享一份权重语义和一套 CPU 算子。有状态 EP 角色计划消费各自的本地专家视图，已用缩小权重
验证逐层路由、规约及两轮接续。最重布局的 157.65 GB 权重估算以 rank-local 闭包为前提。T03 对实际
装载字节和 200 GB 峰值复核。
