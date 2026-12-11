# Spec 283 实验设计与调用链

## 对照与自变量

以同一模型图、量化、tokenizer、生成选项、CUDA/ORT 版本和请求输入比较。以 K 表示参与 Provider 数，L 由已验证图推导。以本机显卡 UUID、驱动和隔离前缀标识每次环境。关闭其他 GPU 负载，固定可见 CPU 和宿主总预算，记录各进程 affinity、线程和 GPU UUID；同卡每进程 allocator 的额度不能被当作整卡隔离。OneProvider 也经过星形的一条叶链接。本机可用 2 张 22 GB 卡，资源组固定为：**同卡**（K 个 Provider 全在 GPU0）、**独占**（仅 K ≤ 2，GPU0/GPU1 各一）、**跨卡**（K ≥ 3，2+1 或 2+2）。三组各自计算，独占组不覆盖 K = 3/4。

| 组 | 候选和比较规则 |
|---|---|
| OneProvider | 一个全图运行。固定该节点的 CUDA 执行和真实输出规格 |
| TP-2 | 权重 `[1,1]`、`[1,2]`、`[1,3]`。入围非均衡方案另做角色/叶映射交换，辨别 rank0、采样头或位置偏差 |
| TP-3 | 等权 `[1,1,1]`，中间 rank 偏置 `[1,2,1]`、`[1,3,1]`，末 rank 偏置 `[1,1,2]`，及显式权重 `[3,3,2]`。8 个 KV 头的预测份额依次为 `[3,3,2]`、`[2,4,2]`、`[2,5,1]`、`[2,2,4]`、`[3,3,2]`。等权与显式 `[3,3,2]` 按实际 FFN 区间和执行图判断是否重复 |
| TP-4 | `[1,1,1,1]`、`[1,1,1,2]`。复用同一受保护归约方案。输出权重、实际 head/FFN 范围、归约参与者和每角色计算/等待时间 |
| PP-2 | `[0,a),[a,L)`，a 从 1 至 L−1，36 层模型共 35 项。首段嵌入和末段读出、采样均计入各自开销。以层边界处同时需要的 hidden、残差、KV/其他状态依赖作合法性检查 |
| PP-3/4 | 36 层时种子为 `12:12:12` 或 `9:9:9:9`、`1:1:34` 或 `1:1:1:33`，并加首段一层、余层近均分种子 `1:17:18` 和 `1:11:12:12`。各均衡切点独立做 ±1 层移动，保留非空合法区间。按初筛状态占用和阶段时间，再围绕每个 K 的最佳可行种子单独移动各切点 ±2 层一次，最多 2(K−1) 个新增组合。报告实际候选覆盖，结果是采样范围内最优 |

TP 所有比例（含等权）都显式传 `tensor_rank_weights_by_role` 与 `tensor_projection=partial-sum`，统一走 `sourceBoundTensorPlan`，防止等权落入旧计划而混入执行路径差异。保持同一归约拓扑、融合/执行器和数值模式。避免为获得某个比分而复制待分片的 Attention/MLP。TP 权重按头组与量化块对齐后的**实际比例**解释。记录所有原生拒绝和相同实际区间的去重。对已封存 8 KV 头、block 32 图，预测 TP-2 的实际头数组依次为 `[4,4]`、`[3,5]`、`[2,6]`，TP-3 见上表，TP-4 为 `[2,2,2,2]`、`[2,2,1,3]`。FFN 配额另按 down projection 的块宽计算。脚本从 C++ 回执读取并对照，禁止以预测表代替实际区间。PP 用标定的每层计算时间、边界字节、首尾固定开销和每对阶段传输时间解释短阶段是否值得保留。单请求 decode 关注串行阶段和同步等待；多个独立请求才可能展示阶段重叠或不同 CUDA 进程间的调度收益。

**64/64 工作量按本机契约修正为 32/32。** `NativeGroupProjectionBuilder` 对流式分组的展开上限是 `(1 MiB / 128) / (maxGeneratedTokens + 1)`；K=3/4 时分组操作数随 rank×token 增长，64 输出 token 需要 3×64=192 个操作而上限只有 126，原生在 `ACK_CLOSED` 明确拒绝（`group operation expansion exceeds wire bounds`）。32/32 时上限为 8192/33≈248，3×32=96、4×32=128 均通过，因此正式筛选统一用 32/32，64/64 仅在单 Provider 或 stride 调整后另行验证。这是契约限制，不是资源不足；报告结论时须标明该工作量边界。

**TP-3 的等权对齐。** 当前 `resolveQwenTpRankRanges` 对等权先走 `checkedPart`，8 个 KV 头无法整除 3，有单测锁定拒绝。Spec 283 给显式加权 catalog 增加可选的等权对齐策略，由 C++ 复用现有最大余数分配，KV 整头组和 FFN 整量化块分别计算配额，同余数按 rank 序分配。不启用时保留现有严格整分行为。策略、原始请求权重、实际范围及计划摘要进入装配和回执核对，旧缓存身份不得误命中。验收同时覆盖未启用的拒绝、新模式三 rank 完整还原、各轴合计和量化块对齐、非法空片及选中范围被篡改时拒绝。只有所有轴的实际范围、角色映射和执行语义相同才共享测量样本，两个请求比例仍各有可追溯回执。

## 以研究问题为中心的实验映射

| 问题 | 实验 | 已有数据 | 缺口 |
|---|---|---|---|
| RQ1 怎么切 | 单卡、32/32、3 配对块：OneProvider / PP-3 / PP-4 / TP-3 / TP-4 | 暖中位 77.5 / 85.0 / 84.0 / 114.6 / 126.0 s，全部 0 mismatch | PP-2、TP-2 需物化器；3 配对块只做过 TP-3 |
| RQ2 因素 | 3×3 延迟×丢包网格 + 每档 OneProvider 同链路对照；10 Mbit 基线 | 网格 9 档暖跑；延迟 +2.9%、丢包 +11–15%、(30ms,1%) +117% | 10 Mbit 交互档（按资源移出）；qdisc 回读与万包探针 |
| RQ3 怎么放 | 同卡 vs 跨卡：PP-3 拆 2+1、PP-4 拆 2+2（3 配对块） | 跨卡开销 +1.0% / +0.8%，0 mismatch；跨卡价值=容量，属设计事实、不作实验命题 | K=2 独占未测（无 K=2 布局） |

优先补 RQ3（只需改 `gpu_devices` 重新准备，不依赖物化器），再补 RQ1 的 PP-2/TP-2（依赖物化器），最后 RQ2 的剩余档。

## 分轮实验与链路

1. **校准与布局筛选。** 基准网络 `1 ms / 1000 Mbit/s / 0%`。先用短 CUDA 检查通过各个 K；每个合法布局用固定 32 输入 / 32 输出（见下条原因）在同一资源组内做 3 个独立、随机顺序的配对块。每块 OneProvider 夹测一次，测冷启动与已加载后的首 token 和稳态耗时，筛选用暖请求。每个 K×模式只选一个可行候选进入网络矩阵，均衡方案的对照留在基准筛选表。候选先满足三块均完整正确和内存合规，再以暖请求中位耗时排序。5% 内按较小整卡峰值和规范候选 ID 依次排序。PP-3/4 的 ±2 层搜索锚定该 K 的最佳初始候选，相同边界去重，非法的保留拒绝记录。
2. **完整网络矩阵。** 在所有入围布局上跑 `3×2×3=18` 个对称条件（本机已按资源调整为 3×3 延迟×丢包网格（1 Gbit），10 Mbit 仅测基线且无影响，交互档移出，见 `evidence/T03-network-matrix.md`），用相同 64/64 请求和3 个独立配对块，显式分开基准、单因素与交互项。各网络块配同链路 OneProvider。预先打乱网络块及块内布局顺序，记录实际顺序。若某个网络档在统一截止或容量约束下全失败，保留失败分母与首次失败边界。高带宽和低带宽都跨全部损耗和延迟，不能只测三项各自的最坏点。
3. **确认与负载。** 用冻结且不同的第二份 token 输入进行独立确认（长请求受流式展开上限约束：K=1 约 90 token、K≥3 约 32 token；`512/512` 与 `4096/512` 在本契约下不可表达，已记录于 T04 证据）。在基准、仅 10 Mbps、仅 30 ms、仅 1% 与三项合并档，确认该档入围的一个 TP 方案、一个 PP 方案及 OneProvider。工作负载为 `512/512` 与 `4096/512`。主要比较 8 个独立配对块，其他条件各 3 个探索性配对块。用 `512/512` 在基准档和初筛中首次观察到布局排序反转的档做并发 1 与 4 对照，未观察到反转时选三项合并档。若正常入口缺少并发调用能力，先验证已有 C++ Requester/客户端并发接口，记录能力缺口，不把串行轮次数冒充并发。用短试跑估算成本，正式矩阵前冻结块时限、总预算和分批计划。同档候选用同一时限。按随机块断点续跑，超时作右删失且计入可靠性，预算用尽的单元记为未测。默认原生请求截止 900 s，预登记 `ack_timeout_ms=1000`、`interest_lifetime_ms=5000`、`max_event_retries=8`、`no_progress_ms=600000` 和原生其余重试参数，沿用已锁定的 4B 策略。进程启动与冷装配记独立预算。Ops 的外层截止覆盖这两项、全部请求截止和关停余量，避免外层先切断原生超时证据。若公共时限对所有候选形成删失，结论是当前时限下不可用；变更时限必须预先记录并另开同档整组。
4. **放置验证。** 对 TP、PP 各选一个已确认布局，增加单弱链路对照。只将其中一条叶边设为 `10 ms / 10 Mbit/s / 0.1%`，其余保持基准，轮换该叶承载的 rank/阶段。先试每个角色一次，再对最优与基准映射做 3 个配对块。可控 CPU 配额差异用另一个单变量对照，保持整机 CPU 预算与模型切分固定。先得出离线推荐。若运行自动放置，使用 `NativeV3Placement` 和真实授权 offer，在独立单元移除 `fixed_placement`，确保至少两种合法映射可被选且每个角色由独立 Provider 承接。固定和自动都记录实际角色映射、可行集合及选择理由。当前策略可能退回角色共置，须如实记录，不能计入 K 个 Provider 的匹配对照。弱链路差异需经标定，CPU 差异需核对实际 affinity/线程份额。只有 GPU 独立或有经验证的资源隔离时，才能给出异构 GPU 放置结论。同 GPU 的不同进程预算仅作同设备调度实验。选择建议用未参与初筛的确认数据验证。

物理拓扑只有 `user:provider0 ... user:providerK-1`，在 User 放 Requester、Controller、Authority 及中心 NFD，各叶放一个 Provider 和一个 NFD。对各 Producer 实际名称前缀配置经相邻面到达的路由，验证叶到叶路由经过中心 NFD、无自回送/捷径，使用 `MiniNdnFacility.routes()` 已有的 UDP face，固定策略、MTU、CS 容量和队列上限（预设每方向 1000 包，标定时记录实际队列配置与网卡 offload 状态）。每新块重置计数或取差值。d 是每方向单边 qdisc 额外延迟，预测叶到 User ICMP RTT ≈2d，叶到叶 ≈4d，另外测 NDN 往返，真实结果含 NFD 和队列。校验单位为毫秒、Mbit/s 和百分数，`loss=0.1` 表示 0.1%。预检读取两端 `tc -s qdisc` 和各节点 `nfdc` face/route/counters。用 ICMP 与 NDN ping、足以填满链路的短吞吐探针及独立统计窗口验证参数与实际效果。本机 MiniNDN v0.7.0 的 `processTopo` 将 `loss`、`bw` 解析为浮点，Mininet TCIntf 将小数丢包配置交给 netem。低损耗档读取两端注入设定，并在每种丢包率的基准带宽上用固定、低负载的序号探针验证每方向至少 10,000 包，报告点估计和 Wilson 95% 区间。其他带宽/延迟组合验证实际 qdisc 并单独记录队列丢包。吞吐探针跑两方向，并额外记录两叶同时竞争时的可用吞吐。探针路径、是否有重传和采样次数随配置归档。若配置不符或预检不通，归类为网络标定失败。记录 MTU、队列、分段、重传、拥塞排队丢包，区分注入损失与其他损失。探针和推理分时运行。 [MiniNDN 链路参数](https://github.com/named-data/mini-ndn/blob/master/docs/experiment.rst)

## 脚本与生产调用链

单一宿主实验入口拟为 `Experiments/run-spec283-qwen-4b-partitions.py`。默认只生成计划，运行时显式传入 `--asset-manifest`、`--recipe-file`、`--model-cache-dir`、`--install-prefix`、`--work-root`、`--results-dir`、`--phase`、`--seed` 和总时长预算。CLI 检查路径与摘要、工具/程序、CUDA 可见性及实验锁，已有近似参数沿用现有入口定义。失败回执写入 cell ID、第一失败边界和已完成请求。只重跑受修复影响的单元，保留旧回执。每资源组复用一个专用工作根，用有界的部署/拓扑/会话生命周期轮转，同一模型目录跨布局复用。包、目录和日志与主仓库隔离。

| 顺序 | 实际入口与所有者 | 脚本要求与需验证的边界 |
|---|---|---|
| 1 模型与参考 | `Experiments/prepare-model-assets.py` → 配方、封存 asset manifest，参考由独立未切分 ORT runner 生成 | 从本地 manifest 验证模型、量化、图、权重、tokenizer 与请求输入摘要，不发起隐式下载。参考输入直接锁 token ID、BOS/EOS、位置/掩码、批次、greedy 或同一数值策略。主对照固定请求实际输出长度与停止策略，并独立检查每 token、状态 epoch/归属及必要的边界数值。发生近 tie 分叉须报告并定位；不能静默放宽 oracle |
| 2 目录准备 | `Experiments/prepare-native-deployment.py` → `di-prepare-model-cache --asset-manifest … --recipe … --cache-root …` → `source-cache` handle | 调用 `prepare-native-deployment.py --local-profile-file … --asset-manifest … --prefix … --model-cache-dir … --work-root … --namespace …`。profile 引用 recipe、catalog 和 generation options。目录和 `entryId` 取自原生回执。`di-prepare-model-cache` 通过 staging 原子封存 `cache-identity.json` 和内容寻址 `payloads/`。Requester 的 `NativeFilesystemSourceProvider` 打开源，`NativeFilesystemArtifactPublisher::publish` 写同一 entry 的 `objects/`，Provider 通过 `effectiveFilesystemMaterialFetchers` 和 `readNativeFilesystemArtifact` 读取经过 Selection 绑定的对象。部署用户需能写 `objects/`，不能把整个 entry 当成只读挂载。Provider 从共享目录读源与对象，自己的 `--artifact-cache-dir`、ORT 会话等派生状态按角色/设备隔离。未获准的文件和错误对象摘要必须拒绝。Ops 的 `_acquire_cache_lease()` 对同一 `entryId` 同时只承认一个 deployment。所有同模型比较在一个部署内配对或串行轮转，共享目录不并起多个 deployment。冷目录写入时间单列。校验更换拓扑不会重复制权重，缓存权限和清理 lease 正确 |
| 3 生成布局 | catalog `layer_ranges`、`tensor_degrees`、`tensor_rank_weights_by_role` → `NativeRequestCatalog::loadImpl` → `NativeQwenLayerSplit` / `resolveQwenTpRankRanges` → 成员、区间、计划 | 新脚本只枚举输入，切分和范围由 C++ 决定。现有 `load_local_profile` 只接受 1–2 个 stage，且 Qwen 的 rank 角色未按 `tensor_degrees` 展开。内置 `--tensor-rank-weights` 也固定两个参数。扩展显式 profile 的 N-stage/rank 映射，由 catalog 输入各阶权重。User 作为显式节点与控制节点，各叶声明自身角色。仅同卡分组显式启用 `allowSharing`，在 profile 中给每个叶显式声明同一 UUID，在部署中给每个相关 actor 设 `allow_sharing`。由于现有校验按节点归集设备，跨网络命名空间的同一 UUID 还需由宿主侧按所有 actor 共同核算。检查各角色 artifact digest、rank 名、闭包、拓扑节点与实际选择一一对应 |
| 4 启动与放置 | 已安装 `ndnsf-di` 运维入口 → `ops/cluster.py` → `MiniNdnFacility` → `DI_NativeRequester`、`di-native-provider --serve`、Controller、Authority | 复用 native 部署输入和注册程序，拓扑文件及 digest 同时写入 profile。目录模式由 cluster 渲染 `cache_compatibility`，Provider 收 `--cache-compatibility-source-dir`。现有 Ops 为普通 ONNX 的 `source-cache` 拼首条 turn 的 `--input/--output` 作兼容参数，`DI_NativeRequester::readTurnSpecs` 在存在 `turns` 时读取完整数组。主实验一个 cluster boot 使用 `request.independent_requests=true` 的恰好两条独立串行请求。两条各有独立 input/options/output 和 execution ID，同一 PreparedModel 与已启动 Provider，第二条用会话复用事件验暖。Ops 的 `--warmup-first-turn` 不接收 source-cache，MiniNDN 在 `cluster up` 完成后会 closeout，因此并发试验必须在同一个 boot 内经 native Requester 的显式有界批入口提交。检查实际 argv、运行日志和结果。现有 `prepare()` 的本机分支默认仍加入 Repo actor，需在目录模式的配置生成处移除对应 actor、路由和权重调用；验证传统 Repo 模式仍可生成其配置 |
| 5 装配、执行与观测 | `NativeCanonicalRolePreparer::prepare` → Provider admission/assembly worker → `NativeRunnerPreparation`、`NativeProviderRunnerReuseCache`、ORT CUDA；`NativeEpochCoordinator` 处理依赖 | Provider 只读已经验证的源和自己的角色材料，核对源摘要、计划/角色、区间、独立实际 CUDA 执行证据。跨 Provider 的中间张量、控制和最终输出核对实际 Named Data 路径，目录只放模型材料与派生缓存。与现有 Toy 规则一起检查三/四 rank 实际组开工、状态收尾和迟到包不能推进已终止请求 |
| 6 归档与释放 | native JSONL/日志、NFD 与 tc 计数 → 同一 evidence 记录，`cluster down` 和 owned teardown | 一条记录对应 model/run/cell/role/round。脚本检查正确长度、身份、结果、失败原因与清理回执；记录门槛前各基线、本地缓存 lease、每个故障、包路径和可重算统计。超时取消后只清理当前实验拥有的进程/命名空间/接口。保留可重用源和必要证据 |

## 单元契约与运行顺序

- **键与回执。** `cellId` 由资产清单摘要、真实区间及 rank/阶段映射、GPU 资源组、拓扑摘要、工作负载和观测档的规范 JSON 派生。每个 `blockId`、`attemptId`、原生 request ID、实际选择摘要与输出文件分开。相同计划可复跑，执行名和输出路径必须新建。单元回执至少包括 `schema, cellId, blockId, attemptId, inputSha256, outputSha256, planDigest, providerByRole, status, firstFailure, durationsNs, resources, networkDelta, cleanup`。状态限定为 `planned|admission_rejected|infrastructure_failed|oracle_failed|timed_out|cancelled|complete|budget_unrun`，若 CUDA 进程 OOM 或回落，使用 `runtime_failed` 并记录明确的原因码。临时目录不进入源树。生成的 `deployment.json`、topology、已安装资产回执、固定输入摘要和最小运行收据随单元留存，排除私钥及保护材料。
- **脚本控制。** 默认 `--phase plan` 只输出可执行单元与磁盘/时间估算。阶段为 `plan|qualify|screen|network|confirm`，显式 `--budget-seconds` 可限本次分批时长，`--resume` 只跳过已读回并通过身份核对的已完成单元。先验 manifest 与生成 profile 对照，再用安装前缀下 `ndnsf-di cluster check --config FILE`，通过后 `cluster up --config FILE --timeout SECONDS`，归档 `operation.json`，依退出记录核对 `status`，必要时有界 `down`。每次只运行一个持目录 lease 的 MiniNDN 部署。Ctrl-C/预算用尽先取消当前拥有的 boot，记录未开工单元。生成配置失败、运行失败和未运行三个状态不能互换。
- **冷暖与对照。** 源目录首次封存只在一次独立冷准备中发生。每个布局的首请求是 Provider 会话冷启动，仍读取已封存源。第二独立请求只允许相同 layout/role/cache identity 并有 session 命中与 fresh request/KV 证据，才计作暖。目录、装配、会话、请求 KV 四类状态分别留证。每个配对块的新启动顺序由种子生成，布局与同条件 OneProvider 放在同块，冷暖始终按上面的先后。相同布局重复共享的装配只标记为已命中；单独测清空该布局的派生缓存后装配时间。
- **并发入口。** 若已有 native API 能共享 PreparedModel 并并发持有 4 个 `RequestHandle`，扩展生产 Requester 的实验可选入口，提交后再轮询/收取各独立流。每条请求单独首 token、期限、输出和取消，保持流字典有界，统一等待同批全部结束。普通两条串行入口不改语义。并发 1 与 4 运行同一组 4 个冻结且彼此独立的输入，分别排队或同时释放，报告从共同提交屏障至最后一个终态的吞吐、每请求尾延迟及完成率。若尚无正确的 native 并发闭包，该分组停在明确缺口。禁止将重启进程或重建拓扑时间算进 GPU 吞吐。
- **容量与成本。** 每轮记录实际 CUDA UUID 和 idle 显存。先按实际计划检查各 rank/阶段的权重、固定上下文的 KV、ORT arena、CUDA context/workspace 及其它进程叠加，随后用同档短 CUDA 哨兵核对峰值。可分配总量为 `min(物理显存的 90%, 预检空闲显存)`；本机单卡 22528 MiB，故上限 ≈19.8 GB。单 GPU 同卡 actor 使用统一总量而各自记限额。本机实测每 rank 权重 3.0 GB（TP-3 已验证通过）：同卡 K=4 时权重约 12 GB，加 4 个 ORT CUDA context/arena 后需实测确认仍在 19.8 GB 内；跨卡 2+2 时每卡约 6 GB 权重，余量明显更宽。统一采用无 MPS 的正常驱动工作模式，记录 GPU 调频与温度、CPU 亲和分配。Provider 使用同一宿主 CPU 核池，Requester/NFD/Controller 的核预算独立固定，保留逐进程线程数，K 增加时不增加总 CPU 核数。主表同时记录最高单角色占用与整卡共时峰值，不相加各角色发生于不同时刻的最大值。物理显存不足、CUDA fallback、OOM、无会话命中各有独立记号。容量预检失败保留计划和证据，不能通过改用 CPU、减少 K 或调小请求通过。
- **运行预算。** 本机为单机双卡、每 boot 顺序执行。已测 host smoke 的 turn0（含冷装配）为 TP-3 77 s、PP-3 27 s、PP-4 29 s；据此 378 次网络 boot 约需 6–12 小时，71 个布局 × 3 配对块约 2–3 小时，两者合计约 10–16 小时，须用 `--budget-seconds` 分批并在同一工作根续跑。基准最多 71 个分布布局（10 个 TP 候选、35 个 PP-2、至多 11 个 PP-3 和 15 个 PP-4），网络最多 7 个含对照的布局 ×18×3 = 378 次 boot。每次 boot 产生预定的两条独立请求。正式调度按短试跑记录的中位/尾部及硬截止估算，先确保基准完整，再执行已冻结的网络块。不以临时删掉慢配置满足时间预算。单组重试只因可证 harness/平台故障，保持同 cell 同 input，首次失败仍入记录，报告结果如何处理；模型、协议、资源和网络自身失败不得用重跑覆盖。

## 独立正确性判据

正式请求使用 `TOKEN_STREAMING`，固定 greedy（`temperature=0, topK=1`）、输入序列与长度、attention mask、位置和 EOS 策略。先从未切分同版本 ORT CUDA 图生成每个冻结输入的参考输出和状态清单。选择在原生 EOS 策略下能完成指定输出数的输入，输入确认以后不得按某个布局更换。若出现早停，检查完整 EOS 和终态语义，按实际 token 单列，不能混入同长度速度对照。严格要求 token ID 序列逐位一致，事件单调且恰有一个终态，最终输出与流一致。脚本读取 native 输出与 `stream_oracle`/请求级证据。只有参考生成器可以写黄金输出。主表停用会移除输出或 oracle 的 `--performance-only` 分支，采用普通运行计时与诊断档一致的请求语义。

数值资格用短序列验证每个 K×布局家族的首尾及边界代表点，使用 `--capture-complete-kv-state`、`--capture-logits-output` 与有限的 `--capture-max-request-bytes`，比对全部参考位置的 KV/激活（TP 先按实际区间投影未切分参考并按原序重组）。对长性能矩阵停用张量全捕获，仍逐 token 核对输出、预填充与解码状态位置/epoch 及角色归属。用 OneProvider 重复对照和量化数值约束先封存逐 dtype/张量的 `atol`、`rtol` 与参考文件。比较 `|x-ref| <= atol + rtol*|ref|`，形状、支持的 dtype、缺项、NaN/Inf 和长度先严格检查。候选近 tie 的诊断可按参考前缀重放定位首个分歧，原自由解码仍记为 oracle 失败。校验失败后保留最小复现的输入/输出/计划摘要，不把错误结果用于速度排序。

## 时间与判定

分别测离线准备、Provider 进程与 ORT 会话加载、从发请求到首 token、稳态 token P50/P95、总墙钟、完成率/超时、并发请求/秒与输出 token/秒。阶段归因诊断采集 rank/阶段 ORT/CUDA 时间、CPU/同步等待、复制、NDN publish/fetch/validation、包字节与重传，按 request/epoch/edge 关联。用当前原生日志和已安装统计入口。缺失指标明确标 N/A，需要补点时只补无法判定主要问题的阶段。用稳态时间聚合临界区间，核对时钟域相同后才比较进程间绝对时间。可相加的阶段与可重叠的区间分开，禁止把所有 `ORT Run` 或 residual 时间归成网络。记录每进程峰值 RSS/CPU、每设备峰值显存、并发总峰值、GPU 利用率、设备秒和实际执行时间。JSONL 样本与 `tc` 计数用于审计，测量版本固定；完整 trace 只用于配对定位，性能主表使用一致的采样开销。

统一分母和时钟。TTFT 为原生提交到首个可验证 token，稳态间隔样本为第 2 到末 token 的相邻到达差。单请求 decode tok/s 为 `(输出数−1)/(末 token 时刻−首 token 时刻)`，含服务/网络等待。总墙钟到终态，吞吐按完成且正确的 token 或请求数除以并发批的共同释放至最后终态。900 s 超时的样本不能当作刚好 900 s 完成用于计算普通 P95。报 NFD 计数、NDN 内容语义字节和叶端接口实际收发字节，接口计数按边去重并分别保留中心端视图。已分段对象、重传、链路方向和每请求包数不混作一个单位。GPU 秒为运行期间分配的物理设备数乘批墙钟，同卡进程只计一次。另报采样口径下的 GPU 活跃时间。

按独立配对块保留原始值并报告配对中位变化、区间和样本数。筛选统计只用于排序。事先冻结唯一主要比较，默认选基准档 512/512 下最优入围分布式方案与 OneProvider 的暖墙钟对比。确认时以双侧精确符号检验及中位效应区间判定，默认 ≥5% 改善且区间排除无变化方可称为主要时延收益。其余比较报告探索性效应及区间。在相同延迟和完成率下，单列可证的峰值资源节省。按延迟、吞吐、峰值显存、GPU 秒/每千 token 与成功率展示 Pareto 前沿。记录资源上限、成功样本数、网络天花板和不确定性。每个网络档先剔除超出显存上限、准入失败或正确性失败的布局，再给出按单请求时延与并发吞吐分别排序的前沿。PP 单请求预测用各段计算和不重叠边界开销之和，饱和吞吐用最长阶段（加上该阶段不能重叠的传输）估计。TP 用各同步点最晚 rank 完成与剩余通信等待解释，不套用 Provider 数的线性加速。用确认数据核对这套规则能否预测方向与排位。建议输出具体切点/实际范围、角色映射、所需资源和适用链路档。校准外插条件统一标为未验证。当没有共享卡收益或独占卡条件缺失时，照实限定结论范围。

## 静态审计与修正

| 审查 lane | 已检查与修正 |
|---|---|
| 行为及调用方 | `rg` 核对 `prepare-native-deployment.py` 中双 rank CLI、`NativeRequestCatalog::loadImpl` 和 `resolveQwenTpRankRanges`。确认双 stage 准入与 Qwen rank 映射缺口，扩展 TP-3 中间 rank 偏置与可选等权余数对齐，记录实际范围，保持 PP-2 完整扫描 |
| 契约与安全 | 读取 `ops/cluster.py` 的 `source-cache` 渲染及 native 的解析、准备、Provider 参数。目录加载只替换模型发布/获取。确认现有单请求目录 argv 及本机配置仍默认生成 Repo actor 的缺口。补无 Repo 的进程、路由、日志验收和独立多请求边界 |
| 生命周期及错误 | 核对 `ops/minindn.py::MiniNdnFacility` 的拓扑、路由与 closeout。明确节点位置、双向参数、叶间两跳、会话缓存冷热、固定时限与失败分母 |
| 测试、harness 和 oracle | 核对 `tests/wscript` 的 `tp-tests`、`spec242-hybrid-cut-tests`。补 3/4 Provider 必须实际执行、参考状态/长度独立验证、缓存破坏和取消后回收。新增 harness 测试在 `tests/minindn/` 或对应 Python 部署测试入口注册，计划测试用原生 C++ |
| 构建 / source closure | 本机前缀事实：ORT 1.26.0 `/opt/onnxruntime-1.26.0`（含 CUDA EP）、ONNX SDK `/opt/onnx-1.17.0`、NFD/ndn-cxx `/usr/local`、MiniNDN 2.3.1b4；`pytest` 未安装，`tests/python` 需先装。核对 `wscript` 的 `di-prepare-model-cache`、`examples/wscript` 及 `tests/wscript` 的 native targets。当前只交付文档，构建、安装产物摘要和实测 N/A。执行时用 Waf 联建 `tp-tests,spec242-hybrid-cut-tests,di-prepare-model-cache,DI_NativeRequester,di-native-provider,DI_NativeArtifactAuthority,App_ServiceController,di-native-assembly-worker`。安装后记录 prefix 实际 `bin/` 入口、worker 的安装回执路径与实际库 SHA-256，核对 `share/ndnsf/stack-install-manifest.json`，从源码树外的工作目录执行。Ops 配置回归走 `tests/python/test_ndnsf_di_deployment_config.py`，新增验证在现有 Waf/pytest owner 注册 |

审计决定保留完整的 PP-2 切点扫描，PP-3/4 用确定的局部采样覆盖真实负载差异。把 18 档交互测量放到入围布局，避免对全部切点重复长请求。固定独立对照并分开同卡和多卡。源码审阅不能确认更高 rank 的安装闭包、运行时正确性、资源容纳或链路效果，均留待验证。Qwen3‑4B INT4 已确认为正式对象。封存资产摘要的验证是正式运行的前置条件。任务与退出条件见 [tasks.md](tasks.md)。


### 审计收敛记录

1. **入口与模型。** 复核活动 feature、封存资产和当前 HEAD。检出兼容 argv 与 C++ `turns` 解析的区别，保留独立冷暖现有实现。将无 Repo 和 N 角色映射缺口交给原入口修复。
2. **实验识别性。** 固定 TP 的 source-bound partial-sum，分开模型源、派生装配、ORT 会话与请求 KV 的冷热定义，补网络非对称放置对照。区分 GPU 共用、CPU 配额差异与独占卡。
3. **闭包与失败。** 锁定候选生成、矩阵上限、请求超时、采样边界、回执字段和参考验证。将普通测量、完整数值诊断、并发资格使用的入口及结果分别定义。设计中尚未观察的运行边界为 3/4 Provider 真实装配、显存容纳、并发提交、链路标定和模型输出等价。各项已绑定至 T01–T04 的验收及失败状态。

未发生构建、安装、运行或产品修改。这里的审计收敛只覆盖文档和已读源码。
