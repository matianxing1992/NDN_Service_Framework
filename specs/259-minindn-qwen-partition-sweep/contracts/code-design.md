# Code Design: DI Service Authorization and General TP Execution

源码坐标以 spec259@d51f4e247 为准。表中的修改为拟实施内容，当前行为以源码和
[历史证据定位](../plan.md#baseline-and-scope) 为准。验收样本与顺序见 [plan.md](../plan.md)。

## Flow A: Service Permission to Signed Assignment

例：Requester U 调用保持同名的推理服务 S，已获 S 服务权限的 P0、P1 可提供不同分片。
先走单 Provider 的 /Stage/All，再走双 rank TP。两次使用同一份策略和 Controller
版本，每次有独立的 request ID；角色、计划摘要和依赖端点随 Selection 改变。

| 时序 / 源码 owner | 现有调用和数据 | 修改及检查边界 |
| --- | --- | --- |
| 1. 部署 → Controller。[prepare-native-deployment.py](../../../Experiments/prepare-native-deployment.py#L212) 与 [Qwen MiniNDN runner](../../../Experiments/NDNSF_DI_Qwen06B_Native_Minindn.py#L1034) | 两处 policy_text 把 Provider 身份、基础 service 和合成的 service/ROLE/<role> 写进 Controller 配置。（**已过时**：`tp_base_role` 参数已随 T001 删除，现 `policy_text(identities, network, provider_roles)` 不再接受它。）脚本同时生成独立的角色注册、catalog 和 placement。 | 策略生成只使用已配置的服务参与身份。删除 DI role 权限编码及仅用于生成权限的参数。继续生成 DI 角色配置，按布局修改 DI 配置与计划标识。保持 Repo、authority、probe、lease 等既有服务授权关系。检查其余 DI policy 入口，只迁移目标推理服务且调用侧使用新注册合约的生成路径。 |
| 2. ServiceController → ServiceUser / ServiceProvider。[ServiceController.cpp](../../../ndn-service-framework/ServiceController.cpp#L3310) | Controller 按身份读取允许的服务，验证 Control Interest 签名，返回签名并加密的 service allow-list。已验证的策略决定请求、提供及后续授权转换。 | 保持解析器、允许列表、签名和加密格式，无需 Controller 认识 DI。已有通用 Collaboration 使用的合成权限仍可配置。固定 Controller 的策略字节、摘要与代际，观察布局改变时无重新签发角色权限。 |
| 3. 原生 Provider 注册。[NativeInferenceProvider::serve](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceProvider.cpp#L3620)、[ServiceProvider](../../../ndn-service-framework/ServiceProvider.hpp#L2409) | serve 将 NativeServiceDefinition::allowedRoles 传入 scoped collaboration handler。同步 ACK、异步 ACK 和附带 Targeted handler 的变体最终存到 RegisteredCollaborationService。当前这份本地名单也隐式开启 Controller 角色权限检查。 | 增加显式、强类型的 scoped 注册授权语义，区分基础服务授权和现有 Controller 角色授权。由本地 C++ 调用在注册时选择，同记录/代际一起绑定。现有公开重载和旧调用语义保留。核心 NativeInferenceProvider::serve 统一让 sync/async 两条 DI 分支选择基础服务授权，保留非空本地角色名单与原 Targeted handler。上述 DI 示例和 Provider facade 既有 caller 复用 serve。请求字段、环境变量和空名单都不能触发授权语义切换。 |
| 4. Request、能力 ACK → DI 选人。[NativeProviderOfferV4](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderOfferV4.cpp)、[NativeOfferAdmission](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.cpp#L325)、[NativeV3Placement](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.cpp#L398) | ServiceUser 先过调用准入，Core Provider 先过基础服务准入后才执行应用 ACK 逻辑。DI 对 ACK 的 signer、Provider/启动期、请求绑定、offer 新鲜度和能力做 admission。固定分配也从已接纳的候选中找可满足角色的身份。 | 能力与受信身份继续由 DI 验证。Provider facade/DI_NativeProviderExecutable 只从本地配置、可执行 backend 和材料状态生成 offer。保持 NativeOfferAdmission、NativeFixedProviderPlacement、NativeObservationAwarePlacementV4 及现有约束。测试明确固定 placement 的提示不能替代受信能力，缺一 rank 直接失败，无完整 cover 就无 Selection。 |
| 5. 计划封装 → 受保护 Selection。[NativeRequestPlanner](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.cpp#L2294)、ServiceUser / ServiceProvider | Requester 由已选 ACK 构造签名 Selection 的逐 Provider 投影，携带 role、provider、plan/resource/grant bindings 及端点。Core 接收者验签、验 Request/Selection 相关性与受选身份。 | 复用 NativePlannedRequest、NativePlanSealer、逐 Provider 投影和现有 wire。服务授权以 S 的 Controller 状态表示，DI 的 rank/stage 通过 projection 表达，无需编码为权限对象。保持版本、NAC-ABE、授权租约、证书/签名、期限和重放检查。 |
| 6. Core 派发。[ServiceProvider::dispatchCollaborationExecutionAsync](../../../ndn-service-framework/ServiceProvider.cpp#L10471) | Core 先处理 registration generation、输入准入、ControllerVersion/transition 和 allowedRoles，随后用 hasProviderCollaborationRolePermission 检索 service/ROLE/<role>，失败后 handler 未入队。 | 在基础服务模式沿现有 hasProviderPermission 检查本地 Provider 的 S 权限，并与当前代际/权限转换和 work fence 同时成立。保留本地 allowedRoles 匹配以及相同失败收尾。只让旧 Controller 角色模式求取和检查合成权限。追踪普通、流式、Targeted bootstrap 进入 dispatch 的调用点，以及共享注册的无 Selection Targeted 控制入口；控制操作继续通过现有服务权限与同一 registration lifetime。 |
| 7. DI handler 验分配 → 准备执行。[NativeProviderHandler](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.cpp#L3187)、[NativeProtectedProvider](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeProtectedProvider.cpp#L229) | makeNativeProviderCollaborationRuntime 读本地受保护 ctx，解码 inline、fixed reference 或允许的原生 projection。比较 Provider、请求、角色及实际 endpoint；按分支校验 grant、lease、artifact 和本地 runner，validated projection 准备路径与既有 spec 校验路径有不同入口。 | 在可验证的最早处确认所选角色/本地 Provider/请求、attempt/epoch、计划和资源承诺相符。在相应 factory 校验真实 artifact entry、backend、stage/rank 与能力，涵盖 fixed cache hit 和 cold factory；cache hit 同样过本轮权限和分配检查。便宜的拒绝尽量先于 lease 激活；必须先激活的路径用既有 completeExecutionLease/fence 清理。所有校验完成前不排队计算、不发应用张量。旧合法小型 prepared 请求保持现有可验证绑定，缺乏实际绑定的调用应失败。 |
| 8. 输出、失败与撤销。[NativeEpochCoordinator](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.cpp#L1490)、ServiceProvider | coordinator 执行分配并提交已接受的输出，Core event loop 完成 response/stream 和释放 registration lease。安装版 Requester 消费结尾事件，oracle 核对输出。 | 复用同一 work fence、cancel/drain 和 terminal authority。预期未授权时无计算，撤销/配置关停后的旧回调不能提交或继续新步骤。保留独立的服务拒绝、能力不足、分配错误与超时状态。 |

**手推和观测**。U → S 的第一次 Request 的基础服务权限通过，P0 的合法
/Stage/All Selection 当前在第 6 跳失败，因为它没有这条 Controller 角色记录。
新注册语义下，P0 的 S 权限与本地角色注册通过，再由 DI 验完整分配后进入计算。
第二次使用相同策略，P0/P1 的两个新 ACK 对应两份 rank 及各自材料/端点；
P1 若收到绑定 P0 的投影，第 5–7 跳的身份/所有权检查应拒绝。只保留角色授权却
移除 S 权限时，第 2/6 跳拒绝。保留 S 权限但撤掉一个 rank 的实际能力时，
第 4 跳无完整 cover。分别观察未调 handler、未进 runner、无应用 Data、错误码与
后续合法请求。用已授权身份构造失配分配的测试须经过现有保护链，早期签名拒绝不能
覆盖晚一步的分配检查。用一个显式需要角色权限的非 DI Collaboration 负例证明兼容。

## Flow B: Warm TP Step to Token

例：rank 0、rank 1 各持有其已签名的执行计划和同一次生成的状态。以某一解码 epoch
中层 0 的注意力 SUM 为起点，顺着本地计算、远端贡献、归约、FFN 和 token 反馈观察。
真实执行依据 RoleSpec 的步骤与边，同一逻辑也要能执行其他 adapter 的封装图。

| 时序 / 源码 owner | 现有调用和数据 | 拟诊断及证据支持时的最小修改 |
| --- | --- | --- |
| 1. Requester → Execution plan。[NativeRequestCatalog](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.cpp#L1286)、[NativeQwenPlanner](../../../NDNSF-DistributedInference/cpp/adapters/qwen/NativeQwenPlanner.cpp)、[Qwen adapter](../../../NDNSF-DistributedInference/cpp/adapters/qwen/native-qwen-tensor-split.cpp#L708) | Qwen adapter 产出 CALL_SUBGRAPH、SUM_ATTN/SUM_MLP、local KV slot、跨 rank partial 与末端反馈；通用 plan 投影把每个 step、输入 slot 与 producer 绑定。其他 ONNX adapter 用各自合法的 step graph，例如 [native ONNX rank transfer](../../../NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-rank-transfers.cpp#L123)。 | 带实际投影导出每个 epoch 的理论调用、通信与归约次数，核对跟踪。Qwen slicer、量化 kernel、模型层划分和 ONNX 数学保留。可以用现有 catalog 参数改变测试布局，运行时修复只消费通用 step/edge 合约。 |
| 2. 已验分配 → coordinator。[NativeProviderHandler](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.cpp#L4695)、[NativeEpochCoordinator](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.cpp#L436)、NativeProviderRuntime | handler 创建本次 workStatistics，绑定已验证的投影、protected runtime、IO 和 runner preparation。runNativeEpochCoordinator 管 prefill、逐 epoch 状态与 terminal drain；per-step edge 留给 worker，已有 bounded runner preparation 和局部反馈复用。 | 区分准备命中/耗时、等待初始 lineage、运行排队、提交/反馈、最终 drain。只有确认同一边被重复启动或等待发生串行化时，修改对应 owner；维持现有职责，避免 coordinator 提前等待整个 rank 的未就绪 partial。一个 attempt 终结时取消其等待并排空自己的任务。 |
| 3. Worker 执行与挂起。[ProviderRoleWorker](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L831)、[DependencyWaitScheduler](../../../NDNSF-DistributedInference/cpp/ndnsf-di/DependencyWaitScheduler.cpp#L90) | worker 按 sealed step index 从本地 slot 或有界预取取得输入。缺远端输入时保存 cursor 和已收齐的 slot，再释放 worker。支持通知的读取由完整张量就绪触发续跑。只有缺少通知或走旧 collective 路径的调用使用兼容等待器。校验后才运行 SUM 或调用 NativeModelRunner。 | 测依赖完成至接纳、计算恢复和重复扫描/复制。复用现有 step index、deadline 和取消语义，按请求、attempt 与 epoch 关联续跑，每 slot 消费一次。只有同一个封存计划中的已授权读取可以提前，预取额度与应用线程数分别控制。 |
| 4. ORT 会话与本地计算。[OnnxRuntimeModelRunner](../../../NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.cpp#L2174)、[OnnxRuntimeSessionCache](../../../NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeSessionCache.hpp#L25)、NativeRunnerPreparation | CALL_SUBGRAPH 解析 sealed artifact entry，以正确输入槽运行。不同配置有已驻留/缓存或新建 session 分支，旧逐次 profile 曾涉及文件枚举、写盘与读取。 | 实测每次 entry 解析、session create/hit、ORT Run、输入输出搬运与计算占用。若重复建 session 落在主路径，先打通现有缓存租约/runner reuse，保留完整 graph/artifact/entry、backend/device、session 参数和运行时版本键。业务状态保持请求隔离，不共享 KV 或可变 I/O。按下面的 Provider 线程预算验收；单靠调参的收益另列。 |
| 5. Producer 发 partial → peer 取数据。[NdnsfCollaborationDependencyIo](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.cpp#L551)、ProviderGroupCoordinator、ProtectedRuntime | publishOutput 将本地值物化为 wire，按签名计划授权发布；peer 的 bounded fetch 按已授权的 Producer 名取 manifest/segments，验签、验分配、round、producer/consumer、保护与内容承诺。现有共享偏和对象允许已声明的多个消费者取同一对象。 | 分开计 publish ready→Interest 发出→首 Data→验证/重组→消费，区分排队、分段窗口、网络等待、重复获取、安全检查和本地拷贝。若测得多次检索或重复物化，先复用已有 immutable object、fetch/segment 窗口或共享偏和协议；候选按已签名 capability、身份/版本/消费者和已验证的表示匹配。保持原包、完整名、授权与过期逻辑，无新的无条件合并或裸包旁路。仅当现有机制无法表达必要变化再走同任务的成对 producer/consumer 合约变更。 |
| 6. SUM、反馈、结束。[ProviderRoleWorker](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1702)、[NativeEpochCoordinator](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.cpp#L1673) | 只有完整且正确的 contributions 才完成归约，随后运行依赖 FFN、提交 KV 和发布下一 token lineage。worker 早发与 coordinator 延后发布有去重；终止会排空，下轮沿合法前缀继续。 | 分开测已读→归约、归约→下一算子、反馈→下个 epoch 唤醒。若归约/搬运有显著开销，按通用 slot/shape/dtype 复用本地不可变视图或已验证的输出生命周期，保持累加顺序、精度和完整 rank cover。提交前检查 attempt，错误、提前完成或晚包不得推进 KV/epoch。核对 observer 的 token 顺序、缺包错误、取消收尾和下一正常请求。 |

**关键路径验算**。以某轮 atn partial 为例：P0 完成本地子图后在自己名下发布。
P1 先有本地贡献就释放计算 worker 并等待 P0，只有验证完 P0 对应 slot 才将本地、
远端的两份贡献求和。P0 对反向贡献的等待可能与 P1 重叠。记录最后一个必需输入
何时就绪和本地执行何时恢复。用这个等待和 SUM→后续步骤纳入关键路径，两 rank 的
manifest 等待总和只作压力计数。每轮缺任何一项就拒绝该 epoch，不能用已有的另一项
凑出结果。第 2 个暖态请求须验证相同驻留会话能复用、而新的 request/attempt 和
上下文状态分别绑定；跨 Provider 收到的上一请求数据即使同名片段或已缓存也不能进入计算。

### Provider 线程预算

- `deployment.json` 中的 `actor.resources.cpus` 参与 Ops 资源核对。MiniNDN 当前只在
  指定 `--cpu-placement` 时为该 actor 设置亲和掩码。正式样本冻结实际分配，核对声明
  核数与互不重叠的 Provider 掩码一致；默认继承整个宿主掩码的诊断样本只报告可用 CPU。
  统计 `ServiceProvider` 的 Face、handler、ACK、fetch 和精确包读取，DI 的 role worker、
  取消监视、lease 清理、遥测等线程。需要等待计算或网络的工作留有可推进的执行者。
- `NativeProviderHandler` 用 `ProviderRoleWorker::generationReadWidth` 将预取窗口的远端
  贡献数传给 `NdnsfCollaborationDependencyIo`。内联和有签名清单的路径将这个宽度用于
  未完成的根包读取。Core 在读取结果或已验证根包可用时触发 `notifyWhenReadable`。
  Face 回调只投递就绪任务，由 Provider runtime 的单线程有界工作池完成 DI 层的处理。
  解码、解密及张量重建在该线程处理，归约和模型计算仍由 role worker 完成。
  首个 Interest 发出屏障与就绪通知独立。清单的剩余成员
  仍须等 DI 通过执行绑定后才开始读取，沿用原分段 hash、签名和组内重建校验。
  学习到的分段几何及会在根包前预取多段的路径按需启动原读取池。
  关闭时撤销尚未就绪的根包读取，再排空本请求的处理任务。共享池仍可服务其他请求。
  多段成员齐备后的续跑、兼容路径的独立取包池和固定后台线程仍计入总线程预算。
- `DependencyWaitScheduler` 的线程按已接纳的等待数启动，上限仍来自构造参数。
  有可重用的等待线程时直接入队。取消、超时和完成回调沿用原队列的唯一终态；
  空闲时的 Provider 遥测记录已启动的线程数。
  `finish` 在交接完成通知之前释放活跃等待名额，保留 job 的身份和 drain 所有权直到
  回调退出。完成通知可以投递后续任务，生产调用者无需同步等候本调度器的下一任务。
  回归覆盖串行交接、同时等待、关闭和取消。
- Core 的 `BoundedWorkerPool` 将配置线程数作为上限，按活跃任务和排队任务启动线程。
  空闲线程复用到池关闭。配置为零、池关闭或队列满仍按现有规则拒绝投递。
  Native Provider 的应用 handler 和 ACK 使用这些池，任务提交无需在 Face 上执行回调。
- Native Provider 的现有 ACK worker 在形成决定前刷新容量快照，并执行到期的资源采样。
  模型就绪后在安装流程内先采一次。随后同时最多一次采样，剩余 ACK 时间能覆盖原
  读取预算才采，避免临近截止的探测覆盖缓存。其它读取方沿用遥测缓存，资源事实的
  过期判定仍由 `ProviderResourceProbe` 负责。
  可独立启动的采集器保留原调用方式。本机验收同时核对进程线程峰值和 ACK 后的实际生成。
- 从 `ServiceProvider` 和 `ServiceUser` 移除没有生产投递调用的
  `m_cryptoProduceQueue` 和对应销毁调用。`SerializedWorkerQueue` 已随 SDK
  安装，保留其类型和既有用例。现有加密发布继续使用 OpenABE 执行者。
  重编受 Core 对象布局影响的应用，用已安装入口检查启动、生成和关闭。
- `NativeEpochCoordinator` 在已有调用线程运行 role result 的 KV 完成逻辑。
  保留这条路径，异步兼容入口若有可测的额外等待再单独核对。依赖就绪由
  `NdnsfCollaborationDependencyIo` 的已验证读取通知推进 `ProviderRoleWorker`，
  覆盖清单成员齐备和结束路径，移除可替代的轮询等待。随后按实测合并能快速返回的
  Core 和 DI 应用任务、遥测及控制工作，保留队列容量和控制进度。同步等待自身队列
  产出结果的调用须先改为就绪后继续。Face 只做网络事件处理和投递，保持 OpenABE
  已用的 RELIC 线程归属。每个独立队列不必对应一组常驻线程。
- Ops 通过实际 CPU 掩码核对 `actor.resources.cpus`，Provider 创建执行者前从已
  核对的 vCPU 数扣除 Face 和必需库线程，再限定应用并发。用进程创建/退出事件核对
  短生命周期线程，避免只测到稳定线程数。Core 取包执行者在接收外部 Selection 的
  assignment 时便已启动。本地保护组准备复用该执行者，工厂只读已接纳的输入并解封
  本地 key，同池执行时无需等其他取包任务。预算不够时给出实际下限
  和归属。把每个 Provider 三线程作为当前布局的试验目标，包含 Face、一个
  计算及应用就绪任务执行者和 OpenABE。先证明初始化、异步推进和控制取消可在
  该预算内完成，再冻结验收布局。测试期间启动的临时线程和在同一预算运行的子进程
  也需要核对，避免只在稳态采样时看起来达标。
  Provider 关停先关闭接纳，Face owner 以零超时检查 host、session 和 resident 的排空，
  在检查之间处理 Face 事件，沿用各自截止时间。先等 handler 及借用 Context 的任务
  退出，再回收模型租约和缓存。全程跟踪线程创建和退出，并在正常完成和请求进行中
  分别验证关闭。
- 复测时包括 Provider 启动、预热和计时请求。显式观察等待收到首包的读取、
  多贡献方的 SUM、后续 token feedback、边缘失败和终止回收。启动或实跑任一阶段超过
  分配核数则线程预算验收失败。总线程数、同时可运行线程数和队列深度分别记录。

### 依赖完成后调度计算

原路径在 `borrowAndSuspendOnEdge` 释放计算 worker 后，由 `DependencyWaitScheduler`
持有 future 并等待。支持完成通知的精确取包路径现在把等待保存在请求的有界状态里，
再按以下调用链推进。仅支持 future 的旧入口继续使用受限的兼容等待路径。

1. **取包完成通知。** `NdnsfCollaborationDependencyIo` 在现有预取操作上提供一次性
   完成通知，由其原有 fetch owner 维护在途对象数、字节和分段窗口。Face 只处理网络事件
   和投递。内联对象在验签、解密和执行绑定校验后完成。扩展到分段对象时，根包先通过
   Producer、签名及执行绑定检查，才能启动成员读取。成员收齐并通过 hash 校验、重组
   后才通知 role。首 Interest 发出、根包可读和完整张量可用仍是三个独立边界。
   分段路径复用 `startCollaborationSignedExactDataBatch` 的 `onReady`。DI 验证根包后
   调用 `continueAfterManifest()`，保留读取句柄、已验 manifest 与截止时间，再交还
   处理线程。批次结果落定后，通知只投递重组任务。根包、成员读取、重组持续占用同一
   读取额度，取消时撤销尚未开始的任务并排空已开始的任务，保持原始签名与 hash 的验证顺序。
   内联提示允许根包按实际大小退回分段。根包完成后，根据已认证 `segmentCount` 和
   实际内联内容选择读取方式。单包可在 ready 队列完成。余包沿现有 exact batch 的
   字节额度和拥塞窗口发出，通过 `notifyWhenReadable` 续跑。每个批次保存已收段、
   摘要和累计字节，下一次从已接纳位置继续，直到通过完整张量认证。根包、硬截止、
   统计和读取槽贯穿各批次。只支持旧 future 或启用独立预测式首读的入口沿用有界兼容
   路径。用单 ready worker 扣住后续批次中的真实余包，验证独立任务可推进、读取额度
   仍在使用，且取消后迟到包不会重复完成。
   后续与计算合并时，只有全过程可续跑的任务进入应用执行者。
   调用层持有 DependencyIo 至取消并排空。根包或成员完成后，队列任务只持弱引用，
   出队并取得活动所有权后才运行回调。关闭时释放未开始任务的读槽，结算对应 future，
   同时排空已获活动所有权的执行者。迟到的已取消任务不得重新执行。
   复用现有期限和取消判定，为控制与已接纳角色续跑保留
   进度，再用冷态准备和首读失败覆盖从 Core 向应用执行者交接的生命周期。
   认证的 epoch 生成入口通过 `makeDependencyCompletionSubmitter` 投递
   `NdnsfCollaborationDependencyIo` 的就绪任务。原生 Provider 配置一个 handler worker
   并关闭独立 ACK worker 时，允许可挂起的生成与 handler 复用该队列。Core 已验签的
   canonical body 解密及冷 MessageKey 到达后的续步同样投到 handler。等待网络数据的
   兼容读取沿用取包池。模型准备和 role 计算由 `ProviderRoleWorker` 推进。
   `NativeProviderHandler` 持有生成期 IO 到 Core handler 收尾，在调用线程撤销和排空。
   共享模式先内联准备本地保护组，再获取 grant，沿原授权 join 处理失配和撤销。
   其他入口沿用各自的执行者。
   `NativeEpochCoordinator` 在失败退出前关闭准备 guard 并等待已启动准备退出，
   避免仍借用 Core context 时返回。复用 `prefetch-transport` 和
   `native-sampling` 检查余包仍在途时的进展、队列满和取消、异常及终止顺序。
2. **计算队列只接收就绪工作。** `ProviderRoleWorker` 按已有请求、attempt、epoch
   与输入 slot 保留挂起的 WorkItem。完整张量到达后，在应用侧复核该工作仍有效并
   恢复原步骤。每一份已声明贡献到齐后才能执行 SUM。多个 role 的输入可同时在途，
   等待占用有界状态和读取额度。按当前已认证 CPU TP 路径切入，既有仅返回 future
   的调用由兼容入口继续服务，并计入其实际运行预算。每个挂起项只完成一次。
   完成通知只唤醒应用线程。已接纳的步骤在取得应用线程后直接续跑，复用原 slot 与
   guard 校验，从而在 ready 队列满时仍能处理已接纳的工作。事件等待和旧等待队列
   共用排队额度。
   共享队列的对照按通知顺序处理。优先级候选沿同一接口区分
   `runSealedSteps` 提前启动的读和当前 step 所需的全部远端 slot。
   `borrowAndSuspendOnEdge` 的 `notifyWhenReady` 只登记首先遇到的未就绪输入，
   可确认该输入阻塞续跑。多贡献的需求由当前 step 的 slot 集合提供。
   在有界队列按出队时实际需求选择。一次越过后下一次选择取原队首，所有 Worker
   共用该界限。需求只影响出队顺序，依赖名称、认证、读额度、取消及排空保持原契约。
   现有聚焦用例验证任务入队后才被标为需要的顺序，在相同四轮配置对照需求等待与墙钟。
3. **终止与线程回收。** 复用 Collab 的控制订阅和读取截止时间，把取消、到期、读取失败
   和成功投递给同一请求 owner。终态禁止旧回调继续推进、发布或提交 KV；撤销在途
   读取后排空该请求的回调。关闭、超时和迟到包的覆盖须独立于正常推理。应用队列
   给终止和恢复保留容量，模型运行和解包保持在应用执行者上。
   现有 guard 还会发现部分取包层无法感知的撤销。完整控制订阅接通前，挂起期间由
   应用执行者定时复核 guard。运行中的算子和准备任务可以推迟该检查，实际响应仍
   需要与算子时长一起测量。
4. **从调用者到执行者解除同步等待。** 目前 `ServiceProvider` 的 collaboration
   handler 在调用栈上创建 context，
   持有准入 lease，并在 handler 返回后记 `EXECUTION_DONE`。
   `addScopedAsyncCollaborationHandler` 中的异步 API 对应 ACK。
   Core 先把 context、lease 及已注册回调交给有界的 invocation owner。参考
   `AsyncTargetedCompletion` 的一次性收尾，让 `CollaborationHandlerDrainWaiter`
   覆盖已挂起的 invocation，由实际完成和排空触发原终态。同步 handler 保留现有
   返回语义。验证已挂起的请求取消、注册关闭和退出均能收回 context。
   保持 `dispatchCollaborationExecutionAsync` 原有注册代际及 lease 检查。异步 handler
   返回时请求仍为运行中，终止通知只入队，Core 在原授权边界结算一次。注册关闭后，
   队列接纳的结果只能结束旧 invocation，不能发布到新注册或提前写 `EXECUTION_DONE`。
   当前同步 handler 的完成已沿 `finishCollaborationHandlerOnEventLoop` 复核注册代际。
   已响应或已过期的请求保留终态，只补 handler 完成时间。Provider 短借用覆盖状态写入，
   在同一 Face 回合释放借用后调用观察者，以保持观察顺序并允许其重入关闭。
   覆盖两条实际派发入口 `fetchRequestScopedInputAndDispatch` 和
   `OnServiceSelectionMessageDecryptionSuccessCallbackV2`。完成槽归本次已接纳的 role，
   一个 request 同 Provider 的多个 role 各自结算。关闭和到期主动取消并排空；即使
   handler 从未通知或仍留有回调副本，也能回收调用计数。短期 Provider 借用不横跨
   挂起阶段。取消通知在注册锁之外触发，保留关闭期间的 Face pump。分别测试同步
   通知重入、回调已排队后关闭再注册、无回调、Face 暂停后恢复及正常关闭。
   Core 的 `CollaborationContext::defer` 返回一次性续跑回调。调用线程先退出当前步，
   续跑再经原有有界 handler 池执行。挂起期间原注册的调用计数保持有效；
   回调只弱引用调用，关闭与截止撤回挂起资格。提交会继续借用 Context 的工作时，
   调用所有者在首次挂起后用 `retainDeferredWork` 保留 Context 和注册排空租约。
   工作完成且最后一个借用回调退出后再释放租约。Core 在执行步骤及该租约都退出后
   结算原 Face 生命周期。宿主仍持有 Provider 和 runtime，在独立于它们各自工作池的
   关闭路径排空，再销毁实体。终态响应继续由原调用所有者处理。
   DI 再将 `NativeProviderRuntime` 的 role 结果交给原有状态完成逻辑，复用 KV
   候选提交和回滚。`NativeEpochCoordinator` 的挂起点同时包括 role join、准备结果、
   token feedback 和先发 Interest 的屏障。按各自完成条件恢复应用任务，保持先发表达、
   lineage 校验、KV 提交和反馈发布的原有顺序，避免同一工作队列等待自身产出。
   `NativeProviderRuntime::submitRole` 把同一套 KV 暂存、提交、回滚和会话租约释放交给
   `ProviderRoleWorker` 的结果结算，结算完毕才完成 future。成功路径使用当前应用 worker，
   失败路径在现有准入或依赖阶段结算一次。`NativeProviderHandler` 的本地 plan 与 V3 role
   提交先保存用于排空的 future 槽，再发布工作；退出时取消还在运行的 role 和网络预取，
   等 role 完成且预取排空后才释放其借用的调用上下文。旧公开异步 future 继续保留析构等待，
   旧同步接口仍在调用线程结算。
   连续生成也使用 `submitRole`，首轮可移交已取得的 READY 会话租约。worker 暂存候选后
   才完成结果，延后提交的 role 仍由协调器在原位置提交。协调器的 `advance` 在提交后
   交回调用线程，Worker 结算 promise 后通知，下一步才消费结果。同步入口复用相同状态，
   在两步之间等待。输入准备、发布以及 DI handler 的生产接线仍属于后续接续范围。
   放弃活动角色时由非 Face 的协调执行者先取消再排空，计时作用域不跨线程挂起。
   接入 DI 时，关闭或到期可先撤回续跑资格，仍在运行的 role 与取包回调须先排空，
   才能释放它们借用的 Context 和执行 lease。结算通知可在提交返回前触发，也可在
   future 就绪后到达。在确认提交新 role 后、调用 Worker 前才取得下一次续跑令牌。
   消费最后一轮结果时直接结算，避免留下无对应工作的挂起。通知只持有安全的续跑令牌；
   即使续跑被拒，也由协调执行者收尾，Face 和 role worker 都不等待自己的队列排空。
   `NativeProviderHandler` 的退出统计和取消监视器同属此次调用。首次挂起时结束
   当前线程的计时 scope，保留统计对象和取消订阅到真正终态，再由拥有执行租约的
   步骤处理状态回执、反馈和响应。不能在首次返回时记请求完成。
   `NativeProviderInvocation` 持有请求统计和执行租约，`completeGeneration`
   负责协调器结果和会话状态交接，`completeRole` 由生成和单次执行共用。
   交接失败回滚拥有执行会话 ID，状态发布持有不可变标识。原生可执行程序在维持
   Face 和 handler worker 的关闭路径上启用续跑。每次 role 提交前从现有 handler 队列
   预分配一个位置和回收任务。Worker 发出结算通知后只转交任务，关闭后的任务由原
   handler worker 回收并排空在途 I/O。队列预留计入原容量，工作池退出前处理完成
   或释放的预留。保留同步入口供未提供该关闭保证的调用者使用。
   已预取的下一轮输入按封存顺序逐项消费。当前输入尚未结算且支持结果通知时，
   协调器归还 handler worker，登记一次通知，续跑后再检查权限、截止和张量。
   续步由 Core 的调用计时器持有，读取回调只弱引用该通知；关闭或到期可先把
   续步交还 handler 回收在途 I/O。首轮输入都可取消时沿用同一读取槽与续跑通知，
   兼容输入沿用顺序读取。读取完成后保留首轮 role 和已接纳输入，等模型准备的
   future 结算再排队开始计算。首读屏障和发布仍保留现有顺序及等待，输入完成与
   首读屏障各有独立语义。
   `PrefetchOperation::notifyWhenReady` 表示结果已结算。网络首读在实际发出 Interest
   或首读失败后通知；本地读取在登记等待后直接返回已就绪的 `firstReadStarted`。
   同一 epoch 的多条首读只在全部启动成功后放行，任意一条先失败都可立即拒绝。
   传输回调只唤醒等待者，后者复核截止与取消，再决定推进或清理。
   先用已就绪和延迟两种输入检查同一调用路径。回调可以同步触发，恢复工作仍须入队，
   防止当场进入下一 epoch 或在 Face 上执行推理。
   `CollaborationContext::publishStreamEvent` 还会通过
   `StreamEventPublisher::publish` 同步等 `publishStreamEventOnFaceEventLoop` 提交。
   要让应用执行者保持可用，必须将这段等待接入同一调用 owner。签名、封装与保留准备
   在应用侧；Face 继续做 Controller transition 复核、IMS 保留及实际传输提交。
   token 提交报错沿现有 publisher 路径撤下该发布者的保留对象并终止流。Face 侧
   `insertDataIntoIMS` 先于 SVS 发布，也可能已应答等待中的 Interest。以首次可见
   操作为提交边界，在其之前检查 invocation、注册代际、attempt、publisher 和截止。
   只有提交成功才允许生成计数递增、反馈发布及后续状态转换。验证扣住 Face 提交时其他
   已就绪工作仍可推进，以及撤权或关闭后不会提交迟到的 token。应用事件的同步调用
   与 Face 在首次写 IMS 前竞争同一个提交权。调用等待到期后，仍排队的操作失去提交
   资格。已取得提交权的操作以真实结果结算，已结算 End 保留原迟到传送和精确重取。
   Face 提交处复核流生命周期与截止，只在实际回调内短借用 Provider。后续异步调用
   使用同一竞争边界，结合 invocation 的完整注册代际与取消通知，保留既有同步入口。
   终态沿 `publishFinalResponse → finishStream → StreamEventPublisher::finish` 保持
   End 一旦本地提交便由保留 Data 提供重试的语义，并在 Core 进入 Response 收尾。
   token 事件的失败语义不适用于已经提交的 End。非采样 role 的 `completeRole` 和
   `failStream` 也必须纳入同一 invocation 与注册 lease，保留多 role pending 计数及
   既有失败 Response。延迟 Face 回调先通过 `RegistrationControl` 短借 Provider，
   再检查调用 fence。Core 在这些回调完成和撤销排空后释放 lease。
   `prepareRunnerAsync` 在 future 结算后通知，队列拒绝也走同一结算边界。首轮取包若在
   准备结束前失败，`NativeProviderHandler` 的准备闭包仍借 `ctx`，调用所有者须在释放
   Context 之前撤销并排空准备。分别验证扣住首轮输入、扣住准备、准备队列拒绝，以及
   准备被扣住时首读失败。续步仍按原承诺检查授权和截止。
5. **按 Provider 预算合并执行者。** 最后合并可共用的 ACK、处理和遥测工作。
   原生 Provider 配置 `ack-threads: 0` 时，异步 ACK 和随 ACK 请求触发的遥测采样
   复用 handler worker。正值保留专用 ACK 池。共享队列沿用原 ACK 截止、取消检查和
   Face 提交，两种配置均须核对实际 ACK 和生成结果。专用池的 `ackQueueDepth`
   不覆盖共享队列等待。
   保留控制、取消及已接纳请求续跑所需的队列容量。Face 仅收发与投递，OpenABE 保持
   执行归属。两者、应用执行者、ORT 额外 worker 和临时启动线程均计入实际 vCPU
   掩码和总线程预算。只有启动、预热、计时和收尾实测都达标后才确认三线程布局。
   `DI_NativeProviderExecutable` 在 `installThread` 中先注册服务，再等待 Face 收到
   Controller 权限。关闭时 `shutdownWithLiveFace` 一边处理 Face 事件，一边等待
   `shutdownResidentState` 排空。因此启动和关闭也要计入临时执行者。复用应用队列前
   先确认两个阶段都能保持 Face 运转，并逐项核对注册返回和关闭依赖。

第一批覆盖同时到达的多贡献、通知前已就绪、等待时另一 role 可运行、重复或迟到
通知、缺成员、取消和排空。用安装版两 Provider 四轮独立校验及全过程线程采样
确定该边界。通过后再收缩协调与 Core 执行者，采用真实预算重跑 TP、PP 和单
Provider 控制。网络并发与线程数分别记录，避免通过缩小预取窗口制造达标。

### TP 调度审计与验证顺序

主线是固定两个 Provider 的 CPU TP 连续生成。一次调用先由 Requester 冻结 ACK、
挑选角色并封装逐 Provider Selection，再由 Core 验证分配和派发。Provider 协调器为
每个 epoch 启动 role，Worker 依据已封计划发起读、等待当前 step 所需的各个 slot。
经验证的全部贡献到齐后做 SUM，采样端再沿流事件、反馈和 KV 提交推进下一 epoch。
三核 R0 的 Core 取包池候选四轮 98.167 s，128 token 和四轮前缀通过独立参考，
线程峰值各为 5。解码 partial 发布至远端 ready 的中位数为 4.204 ms。根包任务的
平均排队低于 0.07 ms，关键 slot 的剩余等待须沿收发和 Face 验证边界继续归因。
[申请与封装](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.cpp#L1880) ·
[Core 派发](../../../ndn-service-framework/ServiceProvider.cpp#L10536) ·
[SUM 读入](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1801) ·
[运行证据](../evidence/t002-warm-tp-attribution.md#core-取包池接手已就绪依赖)

1. **当前 step 与提前预取争用同一应用队列。** 已确认调度对照按就绪通知 FIFO，
   `preferDependency` 只在就绪读处理和准备、角色任务之间轮换。FIFO 原队列元素只有
   待执行函数，公开的 `readyQueueDepth` 只统计角色队列。
   优先级候选给同一读取保留本地需求标记。根包提交到执行
   平均约 9 ms，最大 73–78 ms。累计等待会重叠，也混有应用线程等待 CPU 的时间。
   用请求、attempt、rank、epoch、step、slot 和完整 Data 名联结 Face 到达、Core
   可读、提交、开始、张量可用和接纳，区分关键 slot、提前预取、排队深度和线程
   runnable 时间。用一个应用线程扣住已就绪处理，让未来 step 的签名数据先入队、
   当前 step 的数据后入队，并让另一请求持续提交。若复现队列倒置，再在原有界队列
   优先处理当前 step 所需贡献，并保证旧任务继续推进。当前 slot 的等待尾部和关键
   路径并集都没有下降时，停止扩大这项修改。
   [队列](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1360) ·
   [快照](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1234) ·
   [等待登记](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L850)
2. **step 窗口扩大时，读取数量、保留量和归约等待一起变化。** 认证生成最多提前
   查看八个有 partial 的 step。`generationReadWidth` 用独立读加
   `8 × 最大单步扇入` 给出读取额度上界。同一个全互联 SUM 从两 rank 扩到四 rank，
   每 rank 的窗口上界可从 8 个 partial 到 24 个；实际数量取决于已封计划。
   先在 C++ 按签名计划乱序释放贡献、扣住当前 SUM 最后一份，同时让另一请求或未来
   step 的数据先到。验证所有不同贡献恰好接纳一次，缺包到期前没有部分求和，取消
   不影响其他请求。比较独立的窗口调节与优先级候选，记录在途、保留字节、重取和实际
   关键等待，仅在扩大窗口仍有收益且资源有界时保留。多 rank 扇入用本机 C++ fixture
   验证，安装版继续使用双 Provider。
   [读取上界](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L419) ·
   [预取推进](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1695) ·
   [多贡献负例](../../../tests/unit-tests/di-native-tensor-parallel.t.cpp#L4724)
3. **放置可行、资源已预留、执行已开始是三个边界。** R0 固定放置的 ACK、受选设备、
   实际执行 role 和安全投影都可分别核对。已冻结配置两个 Provider 各声明 1 vCPU，未配置
   execution lease；当前资格验证或 CPU 队列快照不足以证明资源已经锁定。多 role
   同 Provider 的局部 pipeline 路径还会拒绝少于两个 Core handler 的配置。测试先占住
   一个 rank，再发第二请求或尝试共置，分别记录 ACK、DI 可行性、lease、Selection、
   第一个算子和清理。另给已入选 rank 缺少必需的签名 manifest 能力，验证在预期边界
   拒绝且没有发有效 Selection 或启动 ORT。只前移入选前已能判定的资源和能力约束，
   保留派发时的新鲜度、权限和容量复核。动态放置的选择算法及共置收益用独立反例判断。
   [固定放置](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.cpp#L398) ·
   [执行租约配置](../../../examples/DI_NativeProviderExecutable.cpp#L2704) ·
   [局部派发容量](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderHandler.cpp#L3528) ·
   [投影封装](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanProjectionBuilder.cpp#L626)
4. **取消与排空受已入队工作、长算子和 Face 推进影响。** 现有取消 guard 会阻止无效
   输入继续执行。已投递的根包任务仍占 `activeReadyTasks`，需要执行到拒绝和归还，
   Core 的 exact-read 取消由 Face 轮询处理。扣住一个真实算子或已接纳任务，同时
   排入多个已就绪读，随后取消、关闭注册并送达迟到 Data。分别测量取消到最后一个拒绝、
   Face 撤销和请求排空，断言终止确认后无新算子、计算结果发布或 KV 提交，另一请求仍有进展。
   如果尾部主要来自队列，复用原所有权给终止保留推进机会；长算子场景单列其上界。
   [排空](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.cpp#L2056) ·
   [Face 取消](../../../ndn-service-framework/ServiceProvider.cpp#L16184)
5. **同步协调占用执行者，token 反馈和 KV 结算各有独立发布点。** 现有 Core handler
   和 epoch 协调路径等待 role、真实首读、Face 提交或收尾。把这些等待搬到单计算
   worker 会让其无法执行负责完成等待的工作。沿本节前述调用 owner 和状态提交设计，
   分别扣住真实首读、token Face 提交和候选 KV 结算。另一已就绪 role 必须继续，
   未完成首读时不得提前生成反馈。撤权、超时或跨代际重注册须验证迟到操作不会继续
   发布或推进状态，同时保留已提交 End 的原重试语义。普通连续生成与显式 KV 恢复
   分别验证；恢复路径在多 rank 激活失败时用各端终态与 lease 确认清理。
   [首读屏障](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.cpp#L2008) ·
   [Face 提交](../../../ndn-service-framework/ServiceProvider.cpp#L9002) ·
   [恢复激活](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeInferenceClient.cpp#L1308)
6. **实际 vCPU 和进程线程数要分别验收。** `resources.cpus: 3` 声明额度，显式
   `--cpu-placement` 绑定两端到 `0–2` 和 `3–5`。调度上限按启动到退出的 TID
   峰值检查。共享 Core 就绪任务后的 R0 启动到退出实测峰值为 4，运行期由 Face、
   role/ORT、共享 handler 和 OpenABE 组成。保留 Face 的 I/O 职责与 OpenABE
   初始化线程约束。合并 role 与 handler 前必须核对模型准备、角色结束和外部读取的
   同步等待，已开始的计算继续由调用所有者排空。对独立取包模式，保护组工厂和 grant
   仍重叠，提前失败会排空借用 Context 的工厂。共享模式沿现有 inline 工厂及授权 join
   次序执行。兼容同步大对象读取保留独立的有界执行边界。
   `ProviderRoleWorker::takeReadyTurn` 负责在队列锁下选择一次就绪工作，或返回下一次
   guard 检查及硬截止的最早时间。`runReadyTurn` 解锁后只运行这一次工作。私有 worker
   循环掌管等待。接入共享执行者时沿用同一选择与执行入口，让通知安排一个已就绪的
   turn，并有界管理无就绪任务时的唤醒；不能在共享执行者上进入私有 worker 等待循环。
   对 `NativeProviderHandler` 的 KV 恢复准备和旧同步角色入口逐一核对 future 的完成
   所有者。共享执行者只能接收调用方会交还当前 handler 的路径。
   首个输入失败且模型准备尚未结束时，异步协调器取消准备及输入预取，通过已有的
   `WorkReadyNotification` 预留一次 handler 续跑，保留原始异常并在准备结算后报告。
   同步驱动由调用方排空。异步生成提交工作前，由 `reserveOwnedWork` 获取注册排空租约并
   预留一次 handler 清理。Core 撤销时仍在 handler 上丢弃已挂起的 continuation，丢弃时
   调用 `retireOwnedWork` 取消 role、准备和预取。若一个已提交的工作仍在运行，就把该
   工作的普通续跑通知换成清理提交。role 和准备的 ready 引用由相应的 worker 工作持有，
   协调器只保存弱引用。工作完成后使用预留的位置执行清理，随后释放注册租约，关闭后的
   清理没有执行或发布授权。单 handler 模式下，合格的异步生成通过
   `CollaborationContext::attachHandlerWorkSource` 将 `ProviderRoleWorker` 作为一个就绪源
   接入。串行 `BoundedWorkerPool` 在普通任务与该源之间轮转，使用原条件变量等待通知或
   guard 截止时间。就绪源复用同一队列、优先级和 `runReadyTurn`，其通知在队列满时仍能
   合并到该源，逾期处理及 ORT 都在应用线程。已绑定的源通过弱引用访问 Native 状态，
   关闭后不能获得新工作。根包完成由 Core 普通 handler 队列处理，与 role 就绪源轮转。
   同步兼容请求及需要同步恢复 KV 的请求启用原有私有角色线程，
   同一运行时随后保留私有线程模式。实际线程上限由对应布局的完整线程生命周期验证。
   [部署亲和](../../../NDNSF-DistributedInference/ndnsf_distributed_inference/ops/cluster.py#L501) ·
   [DI 等待器](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeProviderRuntime.cpp#L2789) ·
   [兼容池](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.cpp#L651)

四线程快版和三线程当前版都经生产 `PrefetchQueue::dispatch` 处理已就绪的根或分段，
再经 Core `CollaborationContext::makeDependencyCompletionSubmitter` 投递。诊断先在
这个相同入口关联库内已有的通知、提交、开始计数与同名 Data 的发布及接纳时点。三线程版
的 role 运算和这些任务复用一个 handler，使用现有 `attachHandlerWorkSource` 区分
普通任务与 role 轮转。若首个差异在任务开始之前，区分应用线程占用、唤醒与实际运行，
以及生产 Face 的发送或接收侧事件推进。已就绪数据的验证、绑定、取消和清理顺序保持
同一生产路径。已有的根包优先重排未降低等待。测量顺序见
[R0 性能恢复顺序](../plan.md#r0-性能恢复顺序)。

同一配置的[执行者隔离诊断](../evidence/t002-warm-tp-attribution.md#根包完成执行者的三核诊断)
把根包完成交给现有独立单 ready worker，暖态四轮由 200.035 s 降至 100.208 s，计时
阶段稳定线程数由 5 升至 6。当前生成路径通过 `makeDependencyCompletionSubmitter` 复用
Core 取包池。提交已就绪短任务只在空池启动一个 worker。Core 的外部 assignment、
artifact 和 scope key 由 `startCollaborationPreparationRead` 统一接纳。接纳后继续占用
有限的读取额度。本机取包池的两个执行名额对应两个在途准备读取，余项在有界队列等待。
直接引用 canonical BLOB body 时，Face 启动 `ProtectedBlobBodyRead`。段校验完成并
释放传输状态后，才提交应用池解密。解密路径复核该 body 只属于相应的 canonical 直接
引用，并沿用原名称、密钥、权限和内容摘要检查。缓存缺 MessageKey 时继续保留读取额度，
交回 worker。现有 wrapper reader 使用同一 trust schema 的共享验证器，按 Producer
验签并在撤销后回收 Interests。NAC 解封只交付密钥，应用执行者复核授权，再执行
AES 校验与解密。若解封晚于取消或期限，应用准备只结算一次。活动对象持有的密钥在
完成或放弃时清零。manifest 引用与 legacy 名字沿用有界同步等待入口，复用原密钥
认证，收到密钥后在调用 worker 上解密。扣住两份 body 或两把冷密钥时验证已就绪任务
推进、第三次读取保持排队及关闭后无 handler 执行。
`PrefetchQueue` 持有接纳的任务直至结束。`NativeProviderInvocation` 在 handler 上取消
并排空。Core 提交短借 Provider owner，关闭后拒绝新提交，已接纳任务由取包池排空。

[当前候选的抓包](../evidence/t002-warm-tp-attribution.md#core-共享完成路径的收发分解)
显示，3,580 条匹配的首轮解码依赖中有 3,550 条 Interest 在发布返回前已到生产端。
长尾集中在 `Face::put` 返回至生产接口首片及生产、接收接口之间。仅把 Router NFD
固定到与 Provider-0 共用的 CPU 2 时，该次四轮对照耗时增加 4.139 s。继续在原亲和
下拆分生产端 Face/NFD 交接和跨接口转发的长尾。

[链路整形对照](../evidence/t002-warm-tp-attribution.md#provider-链路整形对三核-tp-的影响)
在相同 NFD 路由、带宽和 Provider 核分配下，将两条 Provider 链路的 NetEm 延迟归零，
暖态四轮由 98.484 s 降至 56.407 s。剩余等待按跨 rank 关键路径分析，区分每层必经
的包交换与可重叠的执行区间，复测使用正式拓扑。零延迟测量只用于归因。
[双 rank 归约与 IP 分片对照](../evidence/t002-warm-tp-attribution.md#双-rank-归约与-ip-分片)
保留 0.1 ms 时去掉 Provider 路径的 IP 分片，双 rank 发布结束到输入 ready 的并集仍为
40.053 s。按同名包复核跨接口的调度，应用层优化沿用原链路 MTU。

[调度权重对照](../evidence/t002-warm-tp-attribution.md#face-与-nfd-的调度优先级对照)
将两端 Face 主线程的可运行排队降到约 1 s，四轮耗时仍约 100 s。保留默认调度权重。
[有界队列回归](../evidence/t002-warm-tp-attribution.md#core-依赖完成队列饱和回归)
覆盖只提交 ready 完成任务时的满队列拒绝和排空。混合同步 Core 取包时的排队仍需验证。

[三核单额度对照](../evidence/t002-warm-tp-attribution.md#三核-core-共享池下的单额度对照)
使用当前 Core 取包池时，减少每个 Producer 的前瞻额度使发布后才提交的解码读取由
95 增至 2,187 条。保留双额度。[Core 混合推进用例](../evidence/t002-warm-tp-attribution.md#core-完成任务与缺对象的-admission-同时推进)
验证了缺对象的通用 admission 挂起时，同池的 ready 任务和另一个 admission 可以完成。

第一项先做同名归因与受控两请求用例，把就绪排序与窗口大小分开验证。取消和状态结算
作为同批行为检查；随后关闭 Core 同步等待并核实线程预算。单独记录 ACK/租约和
grant miss 的首轮成本。只有轮次时间显示该支路是限制，再对按 role 并行的 grant
获取检查线程数、首次失败到兄弟操作排空及 Selection 副作用。继续用现有
`native-sampling`、`prefetch-transport` 和 `tp-tests` 验证 C++ 行为，再用独立
模型参考验证安装版。正式样本和控制按[本机测量计划](../plan.md#measurement-protocol)
执行，T004 复用 [双 Provider 矩阵](../plan.md#post-optimization-tp-reruns)。
[grant 请求](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.cpp#L2229)

### 保留完整累加轴的 TP 候选

本机两轮精确 KV 使用原始未切分模型和原容差。[同输入诊断](../evidence/t002-warm-tp-attribution.md#原始基线复核与投影精度对照)
已定位第一处偏差。对 O/down 保持完整 K、用现有 `sliceNativeOnnxLinearProjection`
按 N 切片后，1:1 和 3:1 两种产物在离线 CPU ORT 中与原始投影结果逐值对齐。
下一候选沿如下路径验证两 Provider 分布式行为：

本地部署生成器的 `--tensor-full-k` 写入 Qwen catalog 的
`splitter.tensor_projection: "full-k"`。现有 catalog 默认继续使用原投影。
可同时使用 `--tensor-rank-weights 3 1`。生成器按每层四个 entry 加 INIT/HEAD 配置
会话缓存容量。Repo 中的预制模型句柄绑定 catalog；切换投影后应对新配置运行
`cluster prepare`，并使用该次生成的句柄。
跨 rank 端口声明单会话批量和本次 token 序列轴。传输几何用实际 bundle 张量名及
已封存的通道宽度计算。按预填充和续写各自的包尺寸选择签名 manifest 或单包内联。

| Owner | 候选处理 |
| --- | --- |
| `buildQwenHybridCandidateImpl` / `projectTemplate` | 绑定 ATTN 和 MLP 的前置子图输出为各自 Query/head 或 FFN activation 分片。原 O/down 投影进入各自后续的 `CALL_SUBGRAPH`，其每个输入槽显式绑定 producer rank 和该 rank 的真实通道范围。 |
| Qwen entry 组装和状态绑定 | ATTN 前置子图保留该 rank 的 K/V 所有权。O/down entry 将已接纳的原始激活按通道范围拼接，再使用保持原 K 的 N 轴切片执行投影。消费 O/down 输出的 MLP、下一层 ATTN 或 HEAD 在原残差计算前拼接各 N 分片。使用 entry 内的 ONNX `Concat`，不用新的执行操作或单独的通信服务。 |
| `assembledArtifactCoordinate` / `configureQwenTpRankSpec` | 完整 K 制品和原 K 分片制品使用不同坐标。坐标及缓存身份绑定整个有序分片布局，因为消费图的输入形状也取决于其他 rank。投影 entry 有独立名称，HEAD 的拼接图使用同一个分片布局身份。Provider 从封存 step 和本地 shard 合同核对宽度与分片覆盖后组装。 |
| `ProviderRoleWorker` / `NdnsfCollaborationDependencyIo` | 用已有 `LOCAL_STEP`、`REMOTE_STEP`、端点验证和就绪通知输送所有权明确的分片。1:1 与 3:1 使用已封存的真实尺寸，缺片、遮盖重叠、非法顺序或来源校验失败时不得计算。传输根据实际分片长度选择内联或清单和分段。 |

切分后每层多两个依赖交换，且增加两个 ONNX entry。为实际候选核对
`DI_NativeProviderExecutable` 的 `--runner-cache-entries` 与该角色的已准入 entry 数；
同时测常驻内存、三线程上限和同名发布到 ready 的时间。先用同一候选跑两轮完整 KV 和
相同四轮负载的短对照，确认可比性后再进入正式配对。离线对齐不代替上述验收。

同一规划器支持 `--tensor-full-k-local-output` 候选。每层 ATTN 和 MLP 各归集一次
带来源的输入分片。两个 rank 各用原 O/down 权重计算完整输出，后继子图通过同 rank
的 `LOCAL_STEP` 接纳该输出。Q/K/V、gate/up 和 KV 状态沿用实际分片，支持既有
权重比例。此候选用额外内存与投影计算换两次串行跨 rank 交接。0.6B INT4 的 1:1
方案相对输出分片预计每端多约 44 MiB 的 O/down 权重和缩放数据，另测实际常驻和线程峰值。

`projectFullKSteps` 封存投影输入的 rank 顺序和后继的本地生产步骤。原生组装前，
`validateQwenFullKRankPorts` 校验输入贡献覆盖和本地输出的生产者、slot、类型及形状。
`assembleFullKProjection` 复用完整 K 路径预处理全部输出行；残差和 HEAD 消费原宽度。
源区域和组装制品坐标同时绑定此投影方式，重新准备对应 catalog 的 Repo 句柄。
在相同安装中先跑精确 KV 两轮，再用同一计时口径比较四轮。性能候选的采用取决于
这两个结果及三线程、资源预算和清场证据。

### 子图入口的输入所有权

`ProviderRoleWorker::runSealedSteps` 在完成当前步的全部 slot 接纳后，以同一
`role.steps` owner 引用已密封 step，并把已收齐的 slot 值移入调用上下文。只有尚缺
slot 的阶段能挂起并复用 `stepCollectedInputs`。进入 `run` 后，成功清除该步临时
输入，失败由已有 WorkItem 终止路径结算。`NativeEntryRunner::run` 为实际子模型仅传入
标识、generation lineage、状态模式、guard 和当前 entry 绑定的输入。父层的输入表、
远端边和 step table 继续归父层所有。普通整角色调用保持现有入口。

复用真实 FP32 多端口和原图数值 oracle，覆盖子图的输入绑定、输出和 guard，再在同一
P-256 配置比较两端 `role-adapter` 自占 CPU、ORT 调用数、单 token 间隔及四轮墙钟。
两处变更限于 DI 实现文件，可复用同一套 Core、原生程序及模型材料。该局部优化和
Core/协调线程生命周期具备独立判据，分别验证，避免把局部 CPU 收益归给线程改造。

`runSealedSteps` 在每次 `run` 后只消费 `lastBackendExecution`。当前
`NativeEntryRunner::runtimeMetricsSnapshot` 为此遍历所有 entry，读取每个子 runner 的
统计并重新汇总。先在现有阶段统计中独立测量这段。如果达到优化价值，提供刚完成的
entry 计时，role 结束时仍走现有累计统计。补查本次 request/attempt/epoch 与 entry
的绑定，覆盖未产生计时、旧计时及失败，避免把前一个子图的时间记给当前子图。

**优化选择**。按 [归因协议](../plan.md#attribute-the-critical-path) 留下第一项可
验证假设：例如关键路径上相同 entry 被重复建 session，或下一步的多个独立 fetch
被串行化。记录减少的事件/字节/时间和相应不变量，单独开关验证并复测。如果 network RTT
主要来自必需的逐层因果边，且现有协议已去重，不能把减小签名验证、跳过归约或调大
timeout 当成性能修复。用最小反事实实验确认可能的改法，记录剩余物理上限和未证实份额。

`ProviderRoleWorker::runSealedSteps` 用现有 `WorkItem::SealedStepIndex` 按消费者步骤登记输入边。
准备来源是已验证的角色模板，每条边保持原有遍历顺序，索引和 WorkItem 随等待及恢复转移。
启动取数、从远端 future 取值、校验当前授权、接纳输入和发布走既有入口。不同 rank 数、
同一步的多个输入、非流式 V2 应用输入和失败回收由 `tp-tests` 与真实 ONNX collective 检查。
`origin/KVCache@8027f6c6b` 的相同 Worker 文件没有这个步骤模板路径。签名缓存锁假设
仍需专门证明读取竞争。已有 KeyChain 的 TPM key map 在首签会写入，不扩大并发签名范围。

30 秒目标下先验证 R0 的 P-256 签名配置，保留 RSA 解密、原有信任约束和同一负载。沿
`NativeRequestPlanner` → `NativePlanProjectionBuilder` → 紧凑 epoch 端点 →
`NdnsfCollaborationDependencyIo` 完成每条远端依赖的传输选择。形状可解析时，规划器从
已封存的 producer output slot、实际输入增量和 wire 编码计算预填充及解码的尺寸，
结合 Provider 已签名的能力和完整 Data 包预算，为两个阶段分别固定内联或清单分段模式。
较大模型的单 token partial 同样可规划为清单分段。现有固定清单入口要求准确的段数和
分段几何，紧凑端点还限制生成链路选用该模式。生成扩展须同时覆盖发送端和接收端的轮次
派生，并固定实际 Producer、request/attempt、端点、消费者、模式及相应上限。形状确实
不能预先解析时，只有双方已协商的、有明确包数和字节上限的动态模式才能按签名根解析
实际几何。

预取沿现有有界 exact-read 和撤销逻辑提前排队同一 Producer 的根 Interest。验签后，用
根索引中的确切整包摘要读取分段，并保留现有 AEAD、完整张量和 lineage 验证。可选尺寸
提示只用于调度。验证需覆盖可内联和跨多个包的 decode、不同预填充/解码几何、超出上限、
旧 Provider 能力、前一轮 Data、坏清单、错摘要、丢包和取消后晚到。

`ProviderRoleWorker` 按密封步骤顺序，从当前 step 起最多前瞻八个有 partial 的步骤，
同一步的所有贡献并行启动。Handler 在 epoch 裁剪前按最宽步骤的贡献数和窗口
上限设定该请求的读取额度，并计入 activation、feedback 等窗口外的读取。认证生成
沿用现有应用执行者。Coordinator 仍等待需要先启动的读取确实表达第一条 Interest，Worker 仍在
消费步骤核对张量和 lineage。请求退出时取消并排空该队列；这个上限按请求生效。

`NativeSelectionProjectionRoleFactory` 在该次 Selection 内为不可变的依赖表建立索引。
每个 epoch 从显式依赖 ID（旧端点用 keyScope）查候选，再按原规则核对 Producer、
消费者和 tensor。依赖项保留计划顺序，重分配仍使用原 scope 规则。端点仍逐 epoch 派生
名称及摘要；已派生的对象名直接用于生成清单名并校验名称长度。

目前候选从已验证的 token 输入和封存 step 输出槽计算几何，复用 bundle 编码和 lineage
编码确定字节数。`NativeRequestPlanner` 只采用与签名 ACK 中 Provider 启动期一致的
`manifest-generation-v1` 声明。`NativePlanProjectionBuilder` 在紧凑端点保留预填充几何，
另行绑定解码和收尾共用的分段几何。只有两者段数一致时才绑定共用几何。每次派生把当轮
有效几何纳入原有端点认证和 Data 表示名。`NativeProviderHandler` 在取数和运行前核对
选择、能力、当前 Producer 的分段上限。形状或能力不足的端点沿既有传输，待验证的动态
根模式尚未启用。预热后以累计清单签名、清单验签和分段整包摘要校验计数证明分支实际
执行，再用输出和状态 oracle 校验同一四轮。

### 由有效 Data 驱动 TP 预取补发

对照调度在进入 step 时填充最多八个读 partial 的步骤。它会随计算推进滑动，首轮和
有空位的轮次都可能一次提交多条未来根 Interest。每个 exact-read 持有自己的
`ExactDataCongestionWindow`，按已验证 Data、拥塞标记和重试调整该对象内的发包。
清单模式先发根，验证通过后逐步补成员。因此对象内窗口可限制单个张量的取段，多个
预取对象的根或段仍可能同时挤向相同 Producer 和应用执行者。现有样本确认应用接手
有长尾，根 Interest 突发与网络拥塞的因果关系待对照。 [外层前瞻](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1714) ·
[Core 补发](../../../ndn-service-framework/ServiceProvider.cpp#L14612) ·
[拥塞窗口](../../../ndn-service-framework/exact-data-congestion-window.hpp#L21)

候选在已签名的 step 顺序内保留小量前瞻。首次进入 role 时先提交当前步骤所需的全部
贡献，再为每个 Producer 提交最靠前的两项后续读取。当前 SUM 所需贡献按需发行，
前瞻额度按当前 role 执行与 Producer 计数，独立于当前步骤的必需读。远端贡献通过传输、
lineage、当前性和当前 step 的 slot 唯一性检查并被接纳后，沿同一 Producer 的计划最多补一项根读取，
可以赶在当前 SUM 算子开始前。双额度是诊断候选。单额度已实测显著增加晚于发布的读取。
补发由一次有效的 step 输入推进触发，最多扫描其后七个含可取消 partial 读取的 step。
较快 Producer 的进展只补该 Producer 的额度。未完成读取数、接收保留字节和应用
队列仍各自受限；当前 step 的贡献和 Coordinator 的 activation、feedback 首读
先用其保留额度。复用 `runSealedSteps` 的输入接纳点与有界 exact-read，避免另起
轮询或发包线程。已经提交的未来贡献继续占用该 Producer 的前瞻额，直至其 step 接纳它。
[接纳点](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1863) ·
[真实首读屏障](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.cpp#L2008)

收到根清单、未验证的包、重复通知、取包失败、准入拒绝和取消均不产生下一项预取的进展额度。
已完成或撤销的读只归还该读的在途额度，仍保留的张量独立计入字节预算。
SUM 的 dtype 与 shape 检查在既有运算入口执行，运算失败沿原请求路径取消已发的前瞻。
当前由对象内窗口响应拥塞标记和重传。跨对象补发只接受已接纳 Data 的进展信号，
倍率固定。首次发布前的等待和 Interest 续订分别记录。若双额度对照确认已有 Data
待取时仍因同一 Producer 的重传、标记或应用队列积压而延迟，再试暂停额外前瞻；
恢复时沿有效接纳补发，必需读照常进行。撤销与换 attempt 结束旧窗口，迟到回调只收旧读。
所有候选均保留请求截止、包验证、对象内拥塞控制、
当前 SUM 的完整贡献、原 wire 和 lineage/KV 结算顺序。

验证先使用单 worker 的签名分段夹具，扣住当前慢 rank，记录 Face 实际表达的
Interest 顺序和峰值。释放一个合法的当前贡献后只补约定数量的后续读。
释放坏包、重复 Data 或旧 attempt 无额外补发；取消后只排空。另用多贡献 SUM
验证快 rank 连续响应时，慢 rank 的当前读和其他请求仍能推进。对象内窗口继续跑
现有续发、标记和丢包回归。安装版冻结相同模型、CPU、拓扑、分段上限和队列排序，
单独比较原八步、固定浅窗口、有效 Data 补发，记录实际在途根与分段的峰值、
首波突发、字节、发布前续订、拥塞、当前 slot 等待和四轮墙钟。只在独立参考、
状态与收尾通过且前瞻实际改善关键等待时保留。 [分段窗口回归](../../../tests/integration-tests/exact-tensor-transport.t.cpp#L2293)

### 独立预热和计时 Requester

正式配对复用 `ndnsf-di cluster up --warmup-first-turn --performance-only`。`ops/cluster.py::_up` 在同一
批已就绪 Provider 上先启动独立的预热 Requester，再启动保留四轮对话的计时 Requester，
随后清理 MiniNDN。已安装入口用两份进程回执区分预热和测量。

| Owner | T003 改动与验证 |
| --- | --- |
| `prepare-native-deployment.py::apply_benchmark_turns` | 从同一 fixture 读取文本、输入长度、BOS/渲染规则及生成预算，用现有原生 tokenizer 写入每轮输入并冻结摘要。布局、控制器策略和模型描述由选中的已安装 profile 提供。 |
| `ops/cli.py::build_parser` 和 `main` | `cluster up` 将预热与正式计时选项转交 `run_cluster` 和 `_up`。正式计时限于本机 MiniNDN、CPU、固定分配和带 journal 的流式对话，拒绝同时开启调试、详细计时或采集。 |
| `ops/cluster.py::_up`、`_native_launch` 和 `_close` | 同一 boot 先在同一节点预热，再启动计时 Requester。预热使用独立的 generation ID、journal 和输出，复用已发布句柄。计时只记录启动至退出的墙钟，移除统计、内联 oracle 和额外状态导出。预热失败或缺句柄时停止。超时、取消和清场继续由 launcher 管理。 |
| `NativeProviderHandler` → `NativeEpochCoordinator` → `ProviderRoleWorker` | 按现有统计或 trace 来决定是否收集 Worker 诊断。已发送的 step scope 随执行结果独立传递，使 checkpoint 提交后能发布延迟输出且避免重复发送。依赖及 lineage 验证、状态提交继续走相同逻辑。 |
| `Spec189TwoProviderOracle.cpp` → `validateOnnxReference` | 进程退出后验证固定配置、清场和独立参考。正式计时用原生 journal 的认证 checkpoint 逐轮核对角色、前缀长度与摘要；诊断样本继续使用现有统计、逐轮 checkpoint 导出和严格 KV 校验。 |

成功用例需要看到一个非强制退出的预热进程、单独计时的四轮进程、相同 Provider boot、
预热与计时不同的首轮上下文。模型句柄和暖态命中由同配置的独立诊断样本验证。失败用例
覆盖预热进程错误退出、缺模型句柄和回执与冻结配置不一致。T003 与 T004 复用这一入口。
正式样本用固定角色和独立模型参考验证四轮 token、认证 checkpoint 和连续状态。
[两轮完整 KV 验收](../plan.md#measurement-protocol)在同一安装候选单独执行。沿
`OnnxRuntimeModelRunner`、`OnnxKvStateProbe` 到独立 oracle 核对每个 epoch 的张量，
保留原数值容差和完整覆盖。四轮测量无需全量转储。

## Test and Build Closure

- Core：在 input-admission 的现有 Request→Selection→Provider 集成 fixture 验证
  selection dispatch、签名请求、真实 Controller 权限及派发时撤销。input-identity
  验证 Requester 侧角色匹配和 canonical 约束，不能当作 Provider dispatch 证据。
  利用 tests/minindn/controller-rollover 的配置、现有 selector 与
  installed 启动方式测 lease/version 的失败。受影响的 scoped handler 编译链接由
  ndn-service-framework 与 ndnsf-distributed-inference 正常目标覆盖。
- DI admission：di-epoch-projection 跑 Spec182V3Placement 的
  SharedTpPlanningUsesSignedAckAndReopensFixedSelections、
  RejectForeignSnapshotAndIncompleteRankCover。检查 Spec182OfferAdmission 的
  RejectsAckSignedByOtherThanClaimedProvider 是否进入当前 Waf source closure；
  当前 tests/wscript 中未见该文件的显式记录，若实际 selector 不存在，将该 fixture
  注册到同一 DI 目标并查非空。native-sampling 的 provider assignment cases 验证合法
  rank 和错配；新断言必须走 Core + DI 实际 handler，包括 cache hit。
- Runtime：tp-tests 复用 BothTensorParallelUnitsRunATokenEpochThroughTheCoordinator、
  TwoProvidersExchangeAPartialOverNamedData、LatePartialFailsTheUnitInsteadOfReducingASubset、
  AStepWithTwoRemoteContributionsKeepsBothAcrossItsWaits 和 CancellationTerminatesTheUnitExactlyOnce。
  若更改真实 ORT 或交付边界，补测不同形状/精度、已有非 Qwen FP32 小图，
  通过生产 ProviderRoleWorker、OnnxRuntimeModelRunner 或 DI named transfer 验证改动。
  若原 fixture 使用 mock runner/IO，将其与现有真实 ORT/Named Data fixture 配对；
  mock 通过只证明其对应的时序。例如使用两个/三个合法贡献，独立计算预期结果并在
  一个缺失/晚到时验证不能得到输出。变更的异步 owner 必须纳入实际 sanitizer 装配，
  不用只链接未插桩库的通过结果替代。
- Ops：优先在既有 C++ 已安装入口取得正确性，部署生成和 portable 字段走
  tests/python/test_ndnsf_di_deployment_config.py 及现有 preparation fixtures。
  用已安装 multiturn-oracle 的 --model-reference、--require-multi-token 等与布局
  相容的选项。检查该 oracle 的 role、Provider 数与对话输出断言能覆盖实际布局。若某布局缺独立
  比较，补 oracle 的必要断言后才采信正式样本。涉及的新文件/测试注册核对 tests/wscript、
  tests/check-profiles.json 和安装闭包。

## Design Audit

- **确认并修订**：故障发生在 base service 通过之后。同一 Controller 策略下自由换布局
  既需要更改配置生产方，也需要区分 Core dispatch 语义；只改一个无法闭环。
  针对授权误放，设计用每个本地 registration generation 的显式模式、
  原基础权限与现有 DI 分配准入，共用现有 wire。
- **确认并修订**：旧样本中同一 TP 轮的 manifest 等待次数多，事件区间并发；旧逐子图
  profile 会带来 I/O。两者不能直接证明新候选的瓶颈。先固定可比基线，区分关键路径、
  总等待与诊断开销，再做代码变更和前后成对验证。
- **确认并修订**：内置 prepared 及本地 profile 均有现成双 Provider 路径。使用其
  权重设置、固定放置和原生几何验证覆盖 R1。Hybrid 授权以既有短请求回执结案。
  通用多 rank 和非 Qwen 行为由本机 C++ 用例覆盖。
- **仍需实证**：当前优化热区、达到的加速幅度、本地矩阵的已安装配对结果，以及
  有缺包、晚回调和资源争用时的表现。设计文件没有执行任何实现、构建和实验任务。
