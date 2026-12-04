# Implementation Plan: DI Service Authorization and General TP Optimization

## Baseline and Scope

源码审查基线为 spec259@d51f4e247。Controller 只授权 TP 角色时单 Provider 的失败、
旧 TP 等待与 profile 线索保存在历史提交。按以下命令查阅原始记录。

```sh
git show d51f4e247:specs/259-minindn-qwen-partition-sweep/evidence/mini-ndn-0p1ms.md
```

这份记录与其他机器给出的周报数值用于理解故障。按 [本机范围](spec.md#scope)验收，
使用两组互斥的三核 CPU 掩码运行 MiniNDN。检查安装版 CPU 的逐次 ORT profile
默认关闭，保持原有后端接口。
旧的两个暖态 TP 第 2 轮中，P0/P1 各自的累计 ORT 执行约 2.34–3.72 秒，
而 Requester 对应轮的墙钟约 99–140 秒。每 rank 每轮约 1,850 次 manifest
就绪等待，存在重叠。隔离复测中也观测到大量 profile 文件。由此先检查 trace/I/O、
重叠和跨 rank 关键边，再判断新基线的 CPU、调度和传输占比。

Bug 对照 origin/KVCache@8027f6c6b5e9c339e809da24a85661c183cbb421。
该分支的 ServiceProvider 也在 Collaboration dispatch 使用
hasProviderCollaborationRolePermission。该耦合不是漏移植的修复。
历史记录也核对了该分支的非驻留 ORT 会话 profile 注入。
后续任何 TP 缺陷在落代码前，以实际定位的符号、调用方和回归选择器再查该固定提交。

## Order and Delivery

**Execution mode**: STRICT_SERIAL

本轮先用 MiniNDN 和 Qwen3-0.6B INT4 复测双 Provider CPU TP 基线，再验证通用优化。
T001 的四种布局切换已完成。T004 在 T003 主配置通过后比较权重比例和链路条件。

1. **T001 授权边界**。使用显式 C++ 注册语义，在 DI 服务按基础服务授权派发。
   同一变更闭合 DI 注册、能力与 Selection 校验、部署策略生成及服务撤销回归。
   安装同一候选的 Core、DI、Controller、Requester、Provider 和 oracle，
   用最小 MiniNDN 切换确认授权闭环。这个候选随后作为 TP 优化前基线。
2. **T002 定位关键路径**。先核对推理配置和时间戳覆盖，只在已有统计不足处补有界采样。
   核对 profile 实际关闭，执行小型冷暖运行，再用重复暖态诊断确认主瓶颈。
   记录要修的共同边界和预测会减少的关键路径区间或计数。
3. **T003 通用修复与对比**。按证据改共同 owner，先用聚焦测试和小型已安装 CPU 测试闭合
   实际调用链，再冻结候选、做匹配对比和收尾。每次只保留有独立证据的修复。
   遇编译、资源、运行或测量失败，从首个边界诊断，复测受影响范围。
4. **T004 优化后复测**。复用 T003 的同一 baseline 和 candidate，按本机双 Provider
   矩阵验证权重比例与网络条件变化时的耗时、依赖成本及正确性。

新配置与同版二进制一起交付。旧 DI 文件有意通过角色限制同一服务内部的可提供范围时，
迁移前由部署方审查新的服务授权范围。按角色隔离的业务可显式使用保留的旧 Collaboration
合约，或拆分服务授权域。避免用新策略文件配旧 Provider。无需修改 Controller 策略格式。

## Measurement Protocol

| 项目 | 固定要求 |
| --- | --- |
| 运行入口 | 复用原生 Qwen 发布、Waf 安装和 ndnsf-di cluster。用已安装的 Controller、Repo、authority、Requester、Provider 和 multiturn-oracle。MiniNDN 进程独立，宿主编排只启动、采集和清理。验明加载库/二进制与候选 build-id 或摘要一致。 |
| 模型和工作负载 | 复用 Qwen3-0.6B INT4 的已安装配置模板、源模型和 tokenizer。用 `--benchmark-turns Experiments/profiles/qwen06b-tp-benchmark-turns.json` 固定不同布局的同一四轮。保留原模板的 24-token 诊断输入。正式四轮各 32 输入及 32 输出，提交前缀 64、128、192、256。记录模型、tokenizer、量化和制品摘要、token IDs、BOS、生成选项、采样种子及各轮完成原因。 |
| 网络与进程 | 固定一台主机，使用 `Experiments/Topology/qwen-cpu-tp-star.conf` 的有线星形拓扑。两 Provider 用独立节点、核亲和与相同资源预算。Provider 接入链路目标 1000 Mbps、0.1 ms 单向、0 丢包，其余链路目标 2 ms。记录逐方向实际 tc 配置、ORT intra/inter-op、CPU 资源及 actor PID、boot、身份和角色。 |
| 暖态 | 用安装的 `cluster prepare` 完成 Repo 发布并持久化模型句柄。每个候选块再用 `cluster up --warmup-first-turn` 在同一布局启动不计时的原生 Requester。核对预热退出、新 Requester 使用独立对话、Provider 模型与会话命中。计时四轮按序保留已提交状态。切候选时重启必要 actor 并重新预热，各候选独立持有对话与进程状态。 |
| 冷态 | 基线和候选各做一组有明确缓存初态的短跑，单列材料、会话和首 token。用途是检查安装、冷准备和退化边界；冷样本不进入暖态统计。 |
| 计时与顺序 | 同主机顺序运行，固定 7 个匹配块，交替执行 baseline→candidate 和 candidate→baseline。每个块每候选取一组通过 oracle 的 TP 四轮结果，并配对单 Provider/PP 控制。用 `cluster up --warmup-first-turn --performance-only`，主指标为 Requester 进程启动到退出的单调墙钟。预先固定顺序和预算。TTFT 和 token 间隔由单独的诊断样本归因。 |
| 统计和失败 | 报 7 组原值和每对 1−candidate/baseline，中位数及改善对数。控制比较每对 candidate/baseline−1 的中位数。每个候选块最多对有明确外部环境因的失败补一次，保存原样本和原因。正确性/协议/清理失败不能替换成有效样本；门未过保持未完成。 |
| 证据 | 在[现有实验记录](evidence/t002-warm-tp-attribution.md)中追加命令、source/config/artifact identity、样本、首个失败点、诊断/正式采样设置和回收回执。大型输入放声明的复用缓存。Waf 复用仓库 build 和 build-ASAN-UBSAN。临时配置、PKI、日志和 Repo 状态放显式受管 work root 并清点容量。 |

本机核亲和通过 `cluster up --cpu-placement <json>` 设置。映射键使用配置中的受管 actor ID
或 `nfd.<节点 ID>`，值为本机允许的 CPU 编号数组。独立预热沿用计时 Requester 的
CPU 列表。对照和候选使用同一映射，并从启动回执核对实际 CPU 掩码。

单 Provider、PP 1:1 和 TP 1:1 的主对照固定**每个 Provider 的 CPU 额度**。在本机
将六个可用逻辑 CPU 划成 `0–2` 和 `3–5` 两组。来宾系统报告六个不同的核心，无 SMT
同组。每个 Provider 使用其中一组。

| 布局 | `provider-0` | `provider-1` | Provider 合计 |
| --- | --- | --- | --- |
| 单 Provider | `0,1,2` | — | 3 vCPU |
| PP 14/14 层 | `0,1,2` | `3,4,5` | 6 vCPU |
| TP 1:1 | `0,1,2` | `3,4,5` | 6 vCPU |

准备三个内置布局时统一给 `prepare-native-deployment.py` 传入 `--provider-cpus 3`，写入
各 Provider 的 `resources.cpus`。把表中每个已启用 Provider 的 actor ID 和 CPU 数组
写入 `cluster up --cpu-placement` 的 JSON。启动器要求推理部署中所有受管 Provider 都有
CPU 列表，逐端校验列表长度和 Provider 间的互斥，在启动应用前用 `taskset` 绑定，并从
实际 PID 读回亲和掩码。比较结果报告每端掩码、
Provider 总额度与 ORT 线程数。单 Provider 的另一半核心可以供相同的辅助进程使用。
这组实验回答固定单端配额下三种布局的时延；报告同时给出布局的总核数。
NFD、Repo、Controller、Authority、预热及计时 Requester 沿用相同的 CPU 亲和，并记录与 Provider
共享的核心。匹配模型、签名、链路、预热、ORT 线程设置和四轮 oracle。旧样本若缺任一
Provider 的实际掩码，保留为诊断。

在独立诊断中检查两端的 ORT 调用和实际在核区间。按同一 request、epoch 和子图对齐
相同单调时钟，记录两端所需输入就绪的时间差、就绪至 ORT 开始的时间和同一子图的
重叠区间。用内核调度记录核对同时运行的线程和互斥核心。每个 rank 在所需的本地与
远程输入均已通过接纳后即执行，保持已有依赖约束和取消检查。

TP Provider 的进程线程数上限为分配给该 Provider 的逻辑 CPU 数。固定通信、计算、
控制和后台线程先计入上限，剩余名额才用于共享工作队列；同一 CPU 集合内的并发
Provider 不得分别把同一组核心当作独占额度。部署前核对预算，实跑时从启动和稳定解码
区间采样全部线程，记录掩码、峰值及各类线程的 CPU 占用。ORT 会话仍采用单线程执行，
并计入执行它的工作线程。取包并发由未完成的异步读取数限制，与队列工作线程数分别核对。
若当前布局的固定线程已超过额度，先减少独立线程及同步等待，再复测连续生成与取消，
明确最小可运行预算。线程预算达标前的样本用来诊断性能和资源开销。
磁盘余量低于 MiniNDN 的声明预算时，启动入口提示清理。受管目录实际占用超额仍按预算停机。

四轮计时逐轮检查 32 个输出 token、checkpoint 认证、连续状态和前缀长度
`64/128/192/256`。完整 KV 数值检查单独在同一双 Provider 候选及原拓扑上执行，不计时。
沿用已有短负载的两轮输入、每轮 32 个输入 token 和 4 个生成 token，校验前缀 `36/72`
以及每轮 prefill、decode 和最终状态的全部 KV 分片，原数值容差保持不变。
两个 Provider 启用 `--capture-complete-kv-state --capture-max-request-bytes 536870912`，
用安装版 `multiturn-oracle --deployment-state <短跑状态> --model-reference
--require-exact-conversation 4 2` 对照。四轮正式计时只运行正常推理及交付输出所需的步骤。
请求权限、包验证、连续生成依赖的会话状态、超时与取消继续沿生产链路运行。
关闭调试日志、逐包和逐请求统计、profile、额外 KV 或 checkpoint 导出、内联数值 oracle；
材料准备、预热、独立校验与进程清场均在计时窗之外。校验使用普通 token 输出和
现有会话 journal 中的认证记录，逐轮核对布局、前缀和 checkpoint 连续性。
两轮完整数值门适用于最终候选。旧安装的同负载超差回执保存在
[两轮 KV 复核](evidence/t002-warm-tp-attribution.md#原始安装和当前候选的两轮-kv-数值复核)。
旧安装仍作为四轮计时基线，和候选使用同一逐轮 token、checkpoint 和连续状态检查。

当前 R0 目标为四轮暖态 30 秒内。单次同配置试跑用于筛选候选和定位首个差异，保留
每轮预填充与逐 token 解码的范围、清单根和分段数、证书签名次数、预取到达与接纳时间。
已有单 Provider 和 PP 数据提供对照。正式配对仍按表中的同候选、同工作负载和轮次完成。

### R0 性能恢复顺序

以[历史最快 TP 样本](evidence/t002-warm-tp-attribution.md#历史最快-tp-样本与当前候选)
中的四线程快版和三线程当前版定位阶段差异。冻结 P-256、UDP、标准 99 µs 接入、
双端三核及辅助进程亲和、模型制品和已发布句柄、独立预热、四轮输入及 ORT 线程设置。
沿用原 Role 绑定索引、形状决定内联或分段和双额度按进展补发。角色绑定、签名算法或
网络配置只在单独诊断中比较。根包按 step 优先的旧候选没有净收益，沿用当前普通队列。

1. **复现快版的就绪时序。** 用已核对摘要的快版和当前版在同一宿主 boot 相邻运行，
   先后反转各一次。记录每端实际核掩码、线程、冷暖初态、qdisc 回读及全部退出。
   关闭细粒度事件追踪和逐算子 profile，保留原生聚合统计。按同名的非预填充 partial
   对比发布完成至远端 ready 的 P50/P95/时间并集、根包排队、ORT 和总体墙钟。
   四线程只作为时序诊断对照；历史约 2.1/3.4 ms 和约 0.06 ms 是量级参考。
   [同机反序复测](evidence/t002-warm-tp-attribution.md#同机反序复测四线程与三线程)
   已完成。继续优化时以关闭详细日志的同制品复测为准。
2. **定位第一个变慢的交接。** 按[执行者调用链](contracts/code-design.md#tp-调度审计与验证顺序)
   用一个短的同配置比较拆开生产端 `enqueueDataOnFace → Face::put`、网络和接收端
   验证、通知、`PrefetchQueue::dispatch` 提交至开始、对象 ready 至 Worker 接纳。
   同时区分应用线程运行 ORT、处理已就绪任务和已唤醒但没被调度；按根包与分段成员分组。
   若快版也变慢，先用同一 boot 的标准链路短样本核查 host 唤醒和转发长尾。
   若只有三线程变慢，查清该执行者占用或唤醒机制，再修改那个 owner。现有 CPU 样本
   将一部分开销定位到发 Data 和启动精确读取时的 Face 唤醒。两条路径分别核对独立投递
   的数量、就绪时点与首包延迟；只合并已就绪工作。发布前读取不足时，
   复查[按有效 Data 补发](contracts/code-design.md#由有效-data-驱动-tp-预取补发)的提交
   与在途峰值。只有实际记录到已发布数据排队或重传时，才改额外前瞻。
3. **复测缩短的区间。** 保持 Face 只做 I/O，沿用已有应用队列、端点身份、认证与排空。
   先用同配置证明被修改的区间缩短，确认正常、超时、取消、迟到 Data 与队列满时能
   推进和结算。若回到约一分钟，按双 rank 的发布、等待和接纳时间线，扣掉重叠后挑实际
   阻塞下一层的区间。发布占主导时核对提交与 Face 唤醒，完成任务占主导时核对
   执行者轮转，预填充占主导时单独核对清单和分段。每次只试验一个交接，按同名依赖
   及四轮墙钟核验净收益。验收使用原数值参考、每端三线程和配对改善门槛，记录与
   30 秒优化目标的差距。
   用独立诊断区分等待数据、收到后排队和 Worker 在核执行。只有就绪后调度延迟在相邻
   样本中仍占主导，才对现有 Worker 的有界短轮询做对照，同时观察 Face/NFD 等待、
   Provider CPU 时间和交接尾延迟。保留事件唤醒、取消及过载回退。
   可复现候选就绪后再启动正式七对与两个控制。

Requester 收齐 Provider ACK 并确定角色放置后，为每条远程张量依赖选择传输方式。
规划器用输出的形状、数据类型、编码布局和双方声明的段载荷能力，分别计算预填充与
逐 token 解码的分段数。单包可容纳的输出沿用内联，多段且双方支持时把清单的分段数
和段载荷大小绑定到计划。发布端检查实际编码后的段数和段载荷大小，接收端按同一
绑定预取并验证。形状或能力不足以确定分段时，保留现有分段传输路径。内联也须通过
完整 Data 包的大小检查，超限时在发布任何包之前使用现有分段路径。

### Post-Optimization TP Reruns

每行按该行自己的拓扑、布局和负载配对 baseline/candidate。使用相同四轮暖态输入与
正确性判据。主行复用 T003 的七对结果，其余每行三个交替顺序的配对块。同一行前后
使用相同超时预算，各自完成预热并记录 Provider boot。切换网络条件后读回实际 qdisc。

| TP 复测 | Provider 和布局 | 网络 | 回答的问题 |
| --- | --- | --- | --- |
| R0 | 2 rank 全模型 TP，1:1 | 常规设置 | 主要验收及其他行参照。 |
| R1 | 2 rank 全模型 TP，`--tensor-rank-weights 3 1` | 同 R0 | 慢 rank 及不等分片是否改变关键路径。 |
| R4 | 同 R0 | 10 Mbps，仅压低 Provider 接入带宽 | 优化是否减少或隐藏传输成本。 |
| R5 | 同 R0 | 10 ms 单向，仅提高 Provider 接入延迟 | 优化收益是否依赖逐次往返。 |
| R6 | 同 R0 | 0.1% 随机丢包，仅加在 Provider 接入 | 观察重传、超时与成功率。 |

R1 用真实 catalog、两份源绑定制品和固定角色放置校验实际分片。部署生成器通过
`tensor_rank_weights_by_role` 把相对权重传给原生规划器，按当前源图校验 KV 头、
FFN 区间和 INT4 对齐，再由两 Provider 组装实际切片。前后样本固定同一源模型、3:1
分片比例和放置，分别准备各安装所用投影方式的 catalog 和句柄。若候选使用
本地完整投影，同时记录实际分片与复制的权重、峰值内存及线程。选择、几何核验
和量化验收均使用生产路径。

双 Provider 各用相同的三核预算和互斥掩码。R4–R6 每行只改变表中的一个链路变量，记录
双向 `tc` 实测配置。单 Provider 和 PP 控制只跑 T003。R1、R4–R6 报告配对完成次数，
只对双侧均通过独立参考的配对计算时延差，样本不足时只报告已观测结果。每个超时记录
首个失败边界、已完成轮数与清理状态。可复现的错误输出、协议错误或清理失败仍须修复。

### Installed Execution

每个候选先按 Waf 构建并安装到一致配置的前缀。从对应前缀的控制入口运行已生成的
配置，保存 deployment state 与对应日志，短跑通过后才增加样本。旧二进制文件不得
从其他 checkout 混入运行。下面的路径参数来自本批生成的配置和结束回执。
前后运行的已落盘状态用同一套支持当前部署回执的原生 oracle 和配套库校验。该校验
在计时运行退出后执行，部署进程沿用各自已冻结的安装制品。

```sh
umask 077
sudo "$prefix/bin/ndnsf-di" cluster prepare --config "$config" --timeout "$prepare_budget_s"
sudo "$prefix/bin/ndnsf-di" cluster up --config "$config" --cpu-placement "$placement" \
  --warmup-first-turn --performance-only --timeout "$run_budget_s"
LD_LIBRARY_PATH="$oracle_prefix/lib" "$oracle_prefix/bin/multiturn-oracle" \
  --deployment-state "$state" --require-multi-token \
  --model-reference --require-fixed-role-conversation 32 32
```

上述命令用于四轮生产计时。时序和完整 KV 分别使用独立的短诊断配置，时序诊断使用
`cluster up --timing`。在短跑中核对布局与 oracle 选项的相容性。独立参考在计时结束后执行。
复用拓扑、缓存、权限时，继续确认每组预热之后模型对象已就绪、每次新对话使用独立
状态、结束后无在途角色占用。全部轮次结束后用 launcher 的正常退出路径收尾。

### Attribute the Critical Path

- 使用独立诊断运行记录 Requester 启动、REQUEST→ACK、
  分配/密钥租约→Selection、首计算、TTFT、逐 token 及收尾。逐阶段关联请求、attempt、
  epoch、rank、step、edge。分开记录排队和执行、outbound publication 与 inbound fetch。
- 复用 ProviderRoleWorker 的 InputFetchTiming、StepBackendTiming、OutputPublishTiming，
  以及 NativeProviderHandler 的 request statistics、NativePhaseTiming 和
  tools/ndnsf-di/analyze_invocation_timing.py。必要时对 manifest/段获取、验证/解密/解码、
  复制/归约、session 创建/缓存命中/ORT Run 补最小观测。记录每类计数、字节、重试、
  worker/等待器最大占用、进程/线程 CPU 和可用的系统争用指标。
- 用签名执行计划及发布→检索因果边重建每轮关键路径。两 rank 耗时并排展示，
  取阻塞关键路径的时间段，同一时刻的重叠等待只计一次。报告无证据的剩余墙钟，
  无法可靠连接时只作区间归因。同一 MiniNDN 主机可用共同本地时钟，
  正式计时从 Requester 单调墙钟计算。
- 需要量化观测开销时，使用相同输入配对诊断与正式计时。正式测量记录外层墙钟和正常退出
  结果。观测数据只用于归因。编译/安装、预热、材料准备、失败和收尾一律标明口径。

## Qualification Gates

- T001 回归绑定具体拒绝边界、日志/回执以及无后台 worker/ORT 副作用。先 C++ 聚焦，
  再用同一个 Controller 和策略完成单 Provider、PP、TP 与最小现有 Hybrid 的短请求。
  权限负例用实际已签名的原生入口发起。分别覆盖签名前准入及派发时撤销/过期。
- T003 复用 tp-tests 的生产 worker/带验证的 Named Data 路径、真实 ORT、
  当前共享偏和/多 rank/Hybrid 回归和独立输出参考。变更 transport 时测缺失/重复/晚到/
  取消及下一请求的恢复，变更 session 时测键失配、租约释放、冷重建和并行重用。
  异步等待/生命周期改动用现有 sanitizer 选择器覆盖成功、边界、超时取消和 late callback。
- 每个 warm turn 用已安装 multiturn-oracle 对冻结独立参考逐 token、长度、完成状态和
  已提交前缀/KV lineage 核对。确需数值观测时沿既有 C++ oracle 对被修改边的张量独立比较。
  通过静态收敛和聚焦行为后才启动正式配对。最后核对无悬挂进程、请求、租约、临时
  namespace/interface 或未释放工作根。清理仅回收本次可再生的大件，保留必要结果。
