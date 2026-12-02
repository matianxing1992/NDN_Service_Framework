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
| 3. Worker 执行与挂起。[ProviderRoleWorker](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1499)、[DependencyWaitScheduler](../../../NDNSF-DistributedInference/cpp/ndnsf-di/DependencyWaitScheduler.cpp#L90) | worker 沿 sealed step index，从本地 slot 或已有 fetch future 取输入。一批独立的 step inputs 可同时发起 fetch。缺远端输入时保存 step cursor，在有界等待器回调后续跑，让出计算 worker。校验后才运行 SUM 或调用 NativeModelRunner。 | 测 runnable→run、wait enqueue→start→wake→resume，以及重复扫描/复制。优先复用现有 step index、已就绪/挂起和 deadline/取消语义。若测得可缩短，按当前 step 的独立 slot 有界重叠等待与计算，或去掉重复的索引/拷贝/调度；采用已提交的 attempt/epoch 关联回调。每 slot 消费一次，重复回调不重复唤醒。不得扩到整轮无界预取、忙等或持计算 worker 阻塞。 |
| 4. ORT 会话与本地计算。[OnnxRuntimeModelRunner](../../../NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.cpp#L2174)、[OnnxRuntimeSessionCache](../../../NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeSessionCache.hpp#L25)、NativeRunnerPreparation | CALL_SUBGRAPH 解析 sealed artifact entry，以正确输入槽运行。不同配置有已驻留/缓存或新建 session 分支，旧逐次 profile 曾涉及文件枚举、写盘与读取。 | 实测每次 entry 解析、session create/hit、ORT Run、输入输出搬运与计算占用，核对 CPU core/线程争用。若重复建 session 落在主路径，先打通现有缓存租约/runner reuse，保留完整 graph/artifact/entry、backend/device、session 参数和运行时版本键。业务状态保持请求隔离，不共享 KV 或可变 I/O。若有 oversubscription，先做对照确认并用通用资源/线程设置，T003 正式样本固定相同线程设置；单靠调参的收益另列。 |
| 5. Producer 发 partial → peer 取数据。[NdnsfCollaborationDependencyIo](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.cpp#L551)、ProviderGroupCoordinator、ProtectedRuntime | publishOutput 将本地值物化为 wire，按签名计划授权发布；peer 的 bounded fetch 按已授权的 Producer 名取 manifest/segments，验签、验分配、round、producer/consumer、保护与内容承诺。现有共享偏和对象允许已声明的多个消费者取同一对象。 | 分开计 publish ready→Interest 发出→首 Data→验证/重组→消费，区分排队、分段窗口、网络等待、重复获取、安全检查和本地拷贝。若测得多次检索或重复物化，先复用已有 immutable object、fetch/segment 窗口或共享偏和协议；候选按已签名 capability、身份/版本/消费者和已验证的表示匹配。保持原包、完整名、授权与过期逻辑，无新的无条件合并或裸包旁路。仅当现有机制无法表达必要变化再走同任务的成对 producer/consumer 合约变更。 |
| 6. SUM、反馈、结束。[ProviderRoleWorker](../../../NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.cpp#L1702)、[NativeEpochCoordinator](../../../NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.cpp#L1673) | 只有完整且正确的 contributions 才完成归约，随后运行依赖 FFN、提交 KV 和发布下一 token lineage。worker 早发与 coordinator 延后发布有去重；终止会排空，下轮沿合法前缀继续。 | 分开测已读→归约、归约→下一算子、反馈→下个 epoch 唤醒。若归约/搬运有显著开销，按通用 slot/shape/dtype 复用本地不可变视图或已验证的输出生命周期，保持累加顺序、精度和完整 rank cover。提交前检查 attempt，错误、提前完成或晚包不得推进 KV/epoch。核对 observer 的 token 顺序、缺包错误、取消收尾和下一正常请求。 |

**关键路径验算**。以某轮 atn partial 为例：P0 完成本地子图后在自己名下发布。
P1 先有本地贡献就释放计算 worker 并等待 P0，只有验证完 P0 对应 slot 才将本地、
远端的两份贡献求和。P0 对反向贡献的等待可能与 P1 重叠。记录最后一个必需输入
何时就绪和本地执行何时恢复。用这个等待和 SUM→后续步骤纳入关键路径，两 rank 的
manifest 等待总和只作压力计数。每轮缺任何一项就拒绝该 epoch，不能用已有的另一项
凑出结果。第 2 个暖态请求须验证相同驻留会话能复用、而新的 request/attempt 和
上下文状态分别绑定；跨 Provider 收到的上一请求数据即使同名片段或已缓存也不能进入计算。

**优化选择**。按 [归因协议](../plan.md#attribute-the-critical-path) 留下第一项可
验证假设：例如关键路径上相同 entry 被重复建 session，或下一步的多个独立 fetch
被串行化。记录减少的事件/字节/时间和相应不变量，单独开关验证并复测。如果 network RTT
主要来自必需的逐层因果边，且现有协议已去重，不能把减小签名验证、跳过归约或调大
timeout 当成性能修复。用最小反事实实验确认可能的改法，记录剩余物理上限和未证实份额。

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
- **确认并修订**：两 rank 的内置 prepared 分支和显式本地 profile loader 都有数量限制。
  复测沿现有三节点 fixture 对应的通用 `cluster` 入口、已有的 placement 和原生几何入口
  接线。需要扩生成器时先更新同一 loader 的 role cover 和 Provider 上限测试，保持旧布局输入。
  保留证明通用性的非 Qwen 独立回归，删除旧的混合布局大扫参和额外编排产品需求。
- **仍需实证**：当前优化热区、达到的加速幅度、R1/R2/R3 的已安装运行结果，以及
  有缺包、晚回调和资源争用时的表现。设计文件没有执行任何实现、构建和实验任务。
