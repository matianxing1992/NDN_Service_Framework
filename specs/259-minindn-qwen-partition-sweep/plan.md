# Implementation Plan: Persistent MiniNDN Qwen Partition Sweep

**Status**: Draft. 下列源码位置在 [固定 Experimental 基线](spec.md) 已核对。运行行为、资源峰值和完整矩阵尚待验收。

## Prior Evidence and Scope

周报 P3 已用同一模型比较了单 Provider、PP 1:1、TP 1:1 在三组网络条件变化下的四轮墙钟耗时。其结论可直接保留。Downloads 原版第 6 页还有同一批数据的多种 PP/TP 配比，第 7–8 页的 Hybrid 使用不同的分段、计时和流量口径。259 新增的可比较证据是 **同一 boot 中四种布局的逐请求耗时、实际传输量、等待位置和资源开销**。网络部分只重新测三条有代表性的变化，以便把 Hybrid 和前三种布局放在同一个对照内。中间档位、组合退化、并发请求、GPU、跨物理机推广均沿用各自证据或另立问题。

## Current Source and Change Boundary

| Owner and source | Existing behavior | Scoped change and acceptance |
| --- | --- | --- |
| [Preparations](../../Experiments/prepare-native-deployment.py) and [Qwen wired-star profile](../../Experiments/profiles/qwen06b-wired-star-cpu.json) | 已有 0.6B INT4 资产 recipe、完整模型、PP14、TP2 配置和安装路径。通用 `load_local_profile` 仍限制最多两个角色及两个 Provider。 | 复用模型来源、输入渲染和部署生成。扩展实际消耗三 Provider 的配置路径及注册，按原生 catalog 校验角色集合。用三个声明 Provider、各布局完整覆盖和非法边界拒绝验收。 |
| [Native Requester](../../examples/DI_NativeRequester.cpp), [catalog](../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.cpp), [Qwen slicer](../../NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.cpp) | 每个进程从其配置建立模型和 native placement，再调用 `User::request` 或 `Conversation::request`。`fixed_placement.role_providers` 固定角色映射。原生 catalog 与 slicer 校验 stage、rank、GQA 和 INT4 对齐。 | 一个有限 Requester 进程消费一个布局和一对 turns。更换布局时换 Requester 配置。原生切片、权限及执行链复用。逐案比对实际选中的 Provider 和计划。 |
| [Native Provider](../../examples/DI_NativeProviderExecutable.cpp) | 常驻发布能力，经认证 Selection 接纳任务后才组装和运行角色。Provider 拥有有界 artifact cache 和可复用的 ORT session/runner。`allowedRolesForOptions` 要求其角色在启动 plan 中声明。 | 生成覆盖所有实验布局角色的 serving plan，并为每个 Provider 声明允许集合。启动 plan 登记能力，实际依赖图仍由单案的经验证 Selection 提供。逐案验证兼容的 admission、正确出图及驻留和驱逐。 |
| [Cluster owner](../../NDNSF-DistributedInference/ndnsf_distributed_inference/ops/cluster.py), [MiniNdnFacility](../../NDNSF-DistributedInference/ndnsf_distributed_inference/ops/minindn.py), [config](../../NDNSF-DistributedInference/ndnsf_distributed_inference/ops/deployment_config.py) | 本地 `_up` 管启动、就绪、一次有限 Requester 和 teardown。部署 schema 要求一个 Requester actor。`service_window_seconds` 只适用于 Slurm。 | 扩展现有本地 owner，在同一已就绪 facility 内调度一列串行有限 Requester invocation。仍使用一个 actor、固定身份及路由。保留普通 `cluster up` 的行为。 |
| [Native statistics](../../NDNSF-DistributedInference/cpp/ndnsf-di/request-work-statistics.hpp), [Requester](../../examples/DI_NativeRequester.cpp) and [Provider handler](../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.cpp) | 有请求时间、终态、过程 CPU、传输观察字段及分阶段诊断。 | 先确认字段在当前安装产物中确有观测且能按 ID 对齐。缺少必需指标时在原生观察点补最小计量，由实验脚本关联和汇总。 |

Python 只管配置投影、进程、网络整形和采集。正常准备、授权、ACK、Selection、角色组装、张量收发及推理继续走已安装的 C++ 入口。用现有 Waf 安装清单和本地已装 SDK 路径，不额外搭第二个生产启动框架。

历史 `3d0608619:scripts/spec234-matrix.py` 保存了原版网络参数和逐配置 `cluster up` 的调用。继续使用其有效配比、网络设定证据和原始数据，生命周期和收尾由当前 `MiniNdnFacility` 与部署 owner 提供。针对长驻 Repo，有限 Requester 首次以 `User::prepareStoredModel` 取得布局所需的有效材料引用，再用 `User::openStoredModel` 的已有读取路径复用。如果不同布局的原生准备、引用或组包身份不同，逐布局创建并验证引用，试点核对 Repo 是否复用底层对象，计入实际额外字节。相邻请求使用兼容的专用 handle，不能互换角色包或重用失配摘要。

## Run Lifecycle

1. **Preflight**. 采用可复用的项目内工作根与单一安装前缀。冻结源码提交、安装收据、程序和所载动态库摘要、拓扑和矩阵哈希、原生 catalog 及其精确放置、模型 ONNX 图及权重、tokenizer、fixture 和 seed。确认 CPU 数、线程设置、RAM、磁盘高水位和 run timeout 可容纳小型验收与正式批次。先做静态闭包检查，再进行安装入口小规模验证。模型/Repo 数据、Provider 缓存、临时配置和小结果分别声明预算和保留期。共用一份可验证的源资产，由该 boot 的长期材料来源保活。只物化所选的角色分片，不为每个请求或网络格复制全模型。需要保留不同 catalog 身份时分别保留 placement、recipe 和角色摘要，同时核对基础权重内容一致。
2. **Bring up**. 一次启动有线星形 MiniNDN，节点为 Requester、Provider P0/P1/P2、router；Controller、Authority、Repo 固定在声明节点。准备信任和 NFD 路由，经就绪回执证明各 actor 可服务。记录 namespace/veth、进程 PID、start ticks 和 Provider boot epoch。固定每个 Provider 的 CPU affinity、ORT 线程数和资源预算，记录整台主机的竞争和采样开销。将更长期效的授权作为预检项，沿现有续期路径核对覆盖整个批次。
3. **Run sample**. 编排器将预先验证的一份布局和两轮输入投影到独立有限 Requester 调用。同一 boot 只有一个在测 Requester，同一 actor 身份可重复使用。每个样本使用新 trial、conversation 和文件名，每次提交都有独立 request/attempt。可用种子映射例如 OP 仅 P0，PP14 用 P0/P1，TP 1:1 用 P0/P1，Hybrid 2+1 的前 14 层由 P0/P1 张量切分、后 14 层由 P2 整段执行。最后的 PP 用同样两台 Provider 验证可返回旧布局。提交后逐案核对 ACK、Selection 和角色/计划摘要。未选中节点可以参与发现反馈，不能组装或执行该请求。
4. **Separate residency from KV**. 测量前用不计分的新会话对即将测试的布局做有界 priming，确认预定的模型材料和 ORT session 驻留。正式 Turn 1 从空 KV 发起 `FULL_CONTEXT`。Turn 2 在同一布局、同一角色映射内，消费已提交的 authenticated checkpoint 和声明的下一轮输入。检查前缀长度、生成状态、实际缓存恢复和终态。每对结束都要关闭会话并等待运行时任务 drain。对照布局的相同轮次分别统计。两轮输入和历史长度不同，因果性的 KV 复用测量需要同一后续输入、分别全前缀重算和 checkpoint 恢复的单独配对，当前矩阵只描述两种实际请求路径。首次接触各布局的材料、组装、加载数据另记为 first-touch，带实际命中/未命中。把可观察的真实冷路径分段报告，并保留 OS 页缓存和共享材料的条件。
5. **Change link, then run**. 每次网络窗口切换都先完成前一请求 drain。按 owner 记录的 namespace 和接口修改声明链路两个方向的整形。检查实际 `tc` 配置与计数，以及轻量同路径探针的 RTT/可达性，再等稳定后采样。整形数值是每条指定链路每方向的设定，逐次记录端到端 RTT 与实际作用接口。持续采集前后的路由、链路统计和非选中节点的流量。正式窗口的轻量计量设置固定，故障诊断样本另有标签。
6. **Validate and close**. 用 C++ 结果检查入口核对独立 oracle、退出码、终态、checkpoint 及选中 Provider 的请求结束。只有可证明已释放的失败才允许按原顺序继续。单次 retry 使用新 attempt 和新会话，保留原样本，并有预设次数上限。若 readiness、PID/epoch、路由、安装或资源预算失效，停止该 boot 的取样，带原因标记剩余单元。必要的续跑按新 boot 分组。成功、超时和取消都由同一个 owner drain，再收 NFD/网络，验证作用域内零遗留。

预拟运行入口是已安装 `ndnsf-di cluster up` 的本地 campaign 选项，传一份明确的 matrix、work root 和 output root。一条命令完成预检、一次启动、整批请求、收尾和聚合。普通单次部署与 Slurm 接口保持现有契约。最终选项名由实现与已安装 `--help` 同步给出。

## Experiment Matrix

符号 `a+b` 表示连续两个 pipeline stage，各 stage 覆盖的层区间在布局中明确写出。TP 比例是目标权重，表中范围以原生编译出的实际 GQA 头组和 FFN 通道为准。

| Group | Layouts at the reference link | Question |
| --- | --- | --- |
| Single and two-Provider PP | OP 使用 28 层和一个 Provider。PP 两阶段层数 14/14、9/19、21/7、7/21。 | 单节点基线及切点变化对计算负载、传输和墙钟耗时的影响。 |
| Two-Provider TP | 单 stage 含全部 28 层。rank 目标权重 1:1、1:2、3:1、1:3。 | 同样是两个 Provider，层内同步的成本及权重比例的实际效果。 |
| Hybrid | 前后各 14 层。TP degree 2+1 且首 stage 权重为 1:1 或 3:1。TP degree 1+2 且末 stage 权重为 1:1。 | 只对一段做 TP 的成本，TP 放在前后以及负载偏斜的差别。 |
| Same provider count | 三 Provider PP 9/9/10。三 Provider TP 为 28 层单 stage、目标权重 3:3:2。与上述三 Provider Hybrid 同场比较。 | 固定参与 Provider 数，在相同设备预算下比较两次 stage 交接与不同范围的层内同步。 |

主网络基准 R 设置 **1,000 Mbps、每链路单向 2 ms、0% 丢包**。只有带宽对照降到 10 Mbps。延迟和丢包的对照都保持 1,000 Mbps，且分别仅改变对应参数。P3 的历史延迟和丢包数据对应 100 Mbps，作为单独历史结果保留。封存哪些链路施加配置及探针范围，所有布局使用同一个星形拓扑。

| Sweep | Cases | Paired controls and counts |
| --- | --- | --- |
| Layout | 上述 14 布局，R。输入 32 tokens，最多生成 32 tokens。 | 3 个区组，每布局每区组 1 对请求，共 42 对。 |
| Network | OP、PP 14/14、TP 1:1、Hybrid 2+1 等分。带宽对照为 10 Mbps / 2 ms / 0%；延迟对照为 1,000 Mbps / 30 ms / 0%；丢包对照为 1,000 Mbps / 2 ms / 1%。 | 3 个区组，每区组使用同区组的 R 样本为唯一基准，新增 36 对。 |
| Workload | R 下相同 4 布局。输入增至 128 tokens、生成上限保持 32；输入保持 32、生成上限增至 64。 | 3 个区组，每区组使用同区组的 32/32 样本为参照，新增 24 对。 |

计划正式取样 **102 对、204 次请求**，另有短资格验证、priming 与有界重试。独立脚本在启动前生成完整顺序和矩阵哈希，使用相同种子的随机化顺序安排各区组的网络窗口和窗口内案例，避免总是由某种切法承担开头或结尾。原生 catalog 先校验 14 种布局的角色覆盖和完整层区间，TP 要记录实际切片和权重摘要。任何不支持的必做单元都保留为覆盖缺口，由小型资格验证定位，例如 1+2 Hybrid 的 stage 边界、三 rank 的 ACK 或片段接线。基于实测的单步耗时、priming 费用和压力条件估算整批时间。正式窗口按区组满足性能测量持续时间，单请求可短于窗口；短资格验证与性能数据分开。

## Data Collection and Comparison

| Evidence per sample | Definition and source |
| --- | --- |
| Identity and integrity | `campaign_id, boot_id, block_id, case_id, attempt_id`、seed、模式、网络设定和快照、版本、输入哈希及采样策略。按 `conversation_id, turn, request_id, plan_digest` 接合 Requester/Provider，验证 epoch、实际角色范围和 assignment，存 reference/observed token IDs、EOS 原因、expected 与 actual token count 以及 checkpoint 前后缀及 lineage。 |
| Time | 同一 Requester 单调时钟用实际提交为起点。分别记录 submit → first token、first → last token、last → terminal，以及 submit → terminal 的业务墙钟时间。流式 token 带索引及观测边界（优先 API delivery）；decode rate 为 `(N-1)/(last-first)`，仅 `N >= 2` 且时间有效时计算。单列进程启动、计划/选择、材料取得、组装/加载、prefill、decode、提交 checkpoint 和 drain。分布式阶段需验证 clock domain，重叠区间禁止相加当作独占耗时。 |
| Application transfer | 按 turn、类别和生产者→消费者链路记录对象/段计数、逻辑张量字节、首次发布的唯一 Data wire bytes、接收端交付的 Data wire bytes。类别至少覆盖模型材料、PP 激活、TP 部分结果、初始化参数、token feedback、结果与 KV，区分控制和模型依赖。跨 consumer 的 delivered bytes 分开计数，发布为同一对象则在 unique published 中去重。观测缺字段时记录 `unobserved`，用独立 schema 说明有效的零计数。 |
| Network and compute | 同一请求窗口内采集具名 veth TX/RX，统计每个方向只取一个端点，避免两端累计重复；按链路区分实际总字节（含背景和控制流量）与应用 Data。采集 NFD 和传输层可观察的 Interest、Data、重试、超时、缓存命中和 netem drops，缺少完整观测则标明。保留每角色 CPU 时间、RSS 峰值及整个部署的同期内存，记录组装、runner/session 驻留、缓存命中/驱逐、磁盘峰值。 |
| Oracle and failures | 使用未切分原始 ONNX 图在隔离的 CPU 路径生成独立 greedy 参考结果，固定 tokenizer、量化、BOS、输入序列、最终 token 数/EOS 策略和随机种子。逐轮核对所有 token 及终态和前缀 lineage。首个失败边界记录最后成功标志、下一缺失或错误标志、诊断命令、输出路径和清理状态。无法比较、超时、失败及未运行均有显式状态。 |

用同一个证据根保存小型冻结 manifest、逐请求 JSONL、聚合 CSV 和原始日志索引。每个请求的所有阶段只存一套权威结果，重复分析直接消费它。汇总报告计划数、有效数和失败数，给出每格原始点、中位数与范围，并按区组计算绝对差和倍数。3 次重复保留原始点与区间范围，适合报告本机的观测差异。对比须明确 1/2/3 Provider 的 CPU 总预算差异。同 Provider 数的布局用于相同节点资源下的横向比较。至少输出切分方式对照、带宽/延迟/丢包敏感性、输入/输出长度以及流量—延迟配对图。以实际请求的临界依赖等待证据解释变化，没有可关联的计量时将原因表述为待验证机制。
