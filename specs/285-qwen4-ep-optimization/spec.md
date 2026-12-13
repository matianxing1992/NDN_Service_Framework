# Feature Specification: Qwen4-35B-A3B 专家并行（EP）性能优化

**Feature Branch**: `spec285`（2026-12-13 从本地 `Experimental@e7e97749a` 创建；文档仍放在被忽略的 `specs/285-qwen4-ep-optimization/`）

**Created**: 2026-12-13

**Status**: Draft

**Input**: User description: "wo xiang qing ni yi zui xin de Experimental wei ji chu, xie chu spec285, mu biao shi you hua QWEN4-35B-A3B de zhuan jia bing xing biao xian, zui hao neng rang ta zui jie jin one-provider de biao xian; bu xuyao guan TP/PP, zhi xuyao guan EP(zhuan jia bing xing); mo xing jiu yong wo men yi qian na ge neng zai 2080ti 11gb+32GB nei cun neng zheng chan gyun xing de na ge"

**Baseline**: `Experimental@e7e97749a6109d87f536d0b830b1bba627d14657`（本地 `Experimental` HEAD，领先 `origin/Experimental@b51b5ee92` 一个提交；写 Spec 时工作树干净）

## User Scenarios & Testing *(mandatory)*

### User Story 1 - 在当前基线上重建可复现的 EP-2 与全本地匹配对照 (Priority: P1)

操作者按受跟踪配方重新准备 Qwen4-35B-A3B `UD-IQ4_XS` 两片权重与后端工件，在同一张 RTX 2080 Ti 上用同一候选、同一冻结输入和同一 profile 分别运行全本地（OneProvider 布局）与 EP-2（主角色 + 一个专家角色），跨角色数据只经两个 NFD 的受保护 NDN 对象。操作者得到同一轮内的 TTFT、暖轮解码吞吐、每次交换的 Interest/Data 数与字节、NDN 往返、等待、显存与内存峰值，以及清理回执。

**Why this priority**: 用户目标是让 EP 接近 OneProvider。Spec 282 的 T012 回执来自 `fb0bf543a` 加本地改动；当前树中 `sparse-expert-relay.hpp` 与 `exact-tensor-transport.t.cpp` 的摘要已与回执不同，权重、Strata 重打包、隔离构建与 `strata-ep` 已在 2026-12-10 清理中删除。没有同一候选上的匹配对照，任何"接近"都不可验证。

**Independent Test**: 同一候选各启动一次全本地与 EP-2，各跑两轮 `4096/512`；两轮 512 个输出 token 与冻结独立参考逐位一致；回执可复算。

**Acceptance Scenarios**:

1. **Given** 配方、权重摘要、后端工件与配置已冻结，**When** 在同一候选上各运行全本地与 EP-2 的两轮 `4096/512`，**Then** 两者输出与独立参考逐位一致，并记录 TTFT、暖轮解码吞吐、token 间隔 P50/P95/P99、每次交换的 Interest/Data 数与线上字节、NDN 往返、等待、整卡显存峰值、进程与整机内存。
2. **Given** 权重缺片、摘要不符、GPU 不可访问或输入缺失，**When** 执行准备或启动，**Then** 返回明确失败类别并报告缺失输入，不启动大模型运行。
3. **Given** 一次运行结束，**When** 核对清理，**Then** 所有子进程非强制退出，无残留私有网络、接口、租约或派生缓存。

### User Story 2 - 缩短每次专家交接的受保护往返并逼近 OneProvider 解码表现 (Priority: P1)

操作者针对 US1 测出的热点，每次只做一个可隔离的改动，在同一候选上以交替顺序配对复测全本地与 EP-2，并把节省归因到具体测量项。远端层、专家集合与派发门槛在比较中保持冻结，使 EP 实际执行的远端工作量不变。

**Why this priority**: 这是本 Spec 的核心成果。历史回执显示 EP-2 暖轮解码为匹配全本地的 80.7%（48.888 对 60.596 tok/s），差距约 3.96 ms/token；证据把瓶颈定位在第 19 层逐 token 层内阻塞和每次交换 4 次串行双 NFD/UDP 握手。

**Independent Test**: 同一候选、同一输入、交替顺序的配对启动；报告 EP 相对全本地的比值、每次交换的串行往返数与往返 P50、等待分解和首个失败边界。

**Acceptance Scenarios**:

1. **Given** 一个已测热点和可反驳的预期，**When** 只应用一个可隔离改动并配对复测，**Then** 报告配对收益、区间或失败边界；无收益或回退的改动不保留为默认。
2. **Given** 候选改动触及 Core/DI 的传输、wire 或生命周期，**When** 进入 35B GPU 运行前，**Then** 先通过聚焦 C++ selector 和已安装小模型 CPU 冷暖运行。
3. **Given** 正式配对结果，**When** 判定是否达标，**Then** 只使用同一计时边界、同一 profile 和同一远端放置下的配对比值；未达标时保留实测上限与分解，不改判据、不减少远端工作。

### User Story 3 - 真实 EP 预填充合批与首 token 表现 (Priority: P2)

操作者让 EP 在预填充阶段真实派发：同一执行尝试内按层、按 512-token 块合批，把选中远端专家的完整专家组连同去重激活行一次派发，返回按原路由槽写回后再做原序加权归约。操作者对照全本地记录 TTFT 与逐块位置、槽位。

**Why this priority**: 预填充决定 TTFT，也是 EP 唯一能靠同层多行摊薄交接的阶段。Spec 282 只有合成单层块的证据（映射 EP 与融合全本地中位差 −0.020 ms），没有真实 EP 预填充。

**Independent Test**: 4096 输入的真实 EP 预填充与同候选全本地对照；逐 token、逐块位置和槽位一致；报告 TTFT 与每层每块几何。

**Acceptance Scenarios**:

1. **Given** 冻结的 4096 输入与 512-token 块，**When** 运行真实 EP 预填充，**Then** 每个被选专家的全部位置与槽位都进入远端结果，同块没有剩余本地调用，输出与全本地参考一致。
2. **Given** 缺块、错序、重放、越界行数或取消，**When** 到达依赖准入或终止边界，**Then** 无效输入不推进计算，暂态被回收，未完成的预填充不产生 token。

## Acceptance Evidence Contract *(required for code-backed stories)*

| Story / FR | Production entry / callers | Observable outcome | Independent oracle / C++ selector | Negative / recovery boundary | Dynamic profile / invariant | Evidence owner / path | Batch / Coverage reference |
| --- | --- | --- | --- | --- | --- | --- | --- |
| US1 / FR-001–003, FR-005, FR-010 | 已安装的 `DI_NativeRequester`、`di-native-provider`（全本地对照）；EP 交换经生产 `NdnsfCollaborationDependencyIo`（`NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.cpp:1111`）与 Core `ServiceProvider::CollaborationContext::startVerifiedManifestAuthenticatedExactData`（`ndn-service-framework/ServiceProvider.cpp:7719`）；原型桥接 `tests/integration-tests/sparse-expert-relay.hpp` 与编排脚本是 existing prototype，不是生产资格 | 两轮 512 token、TTFT、暖轮解码吞吐、每次交换的 Interest/Data 数与字节、NDN 往返、等待、资源峰值与清理回执 | 同一冻结输入的独立全本地参考；C++ selector `exact-tensor-transport --run_test=Spec282SparseExpertTransport/*`（`tests/integration-tests/exact-tensor-transport.t.cpp:3870` 起 5 例，Waf `tests/wscript:2042`） | 缺片、摘要不符、GPU 不可访问、输入缺失、远端贡献为零 | `none`（本故事只做测量与编排，不新增解析或生命周期代码）；不变量：同一时刻一个活动实验主体 | DI / 本 Spec 的 evidence | plan 阶段登记 |
| US2 / FR-004, FR-006–009, FR-011 | Core `ServiceProvider.cpp`、`common.cpp`（`TrustSchemaValidator::tryFastValidateData`）、`segment-manifest.cpp`；DI `NdnsfCollaborationDependencyIo.cpp`、`NativeExecutionPlanJson.cpp`（`source_segments` / `max_source_segments`）；适配器 | 配对比值、每方向串行往返数、往返 P50、等待分解、保留或回退决定 | 同 US1，另加 `Spec181ExactTensorTransport` 回归、`message-validator-trust-tests`（`tests/wscript:427`）与计划命名用例；真实模型逐 token 与逐交换贡献对照 | 错误 Producer/轮次/角色、越界几何、迟到、重复、取消、超时、远端不可用 | `asan-ubsan`（新增或修改的 wire 与生命周期路径）；引入跨线程调度时 `tsan`；不变量：终态后不再回调、请求/尝试绑定、创建与清理计数平衡 | DI / 本 Spec 的 evidence | plan 阶段登记 |
| US3 / FR-003, FR-005–006 | 同 US2，另含预填充分组与块边界 | 4096 输入 EP 预填充的 TTFT、每层每块几何、逐块位置与槽位 | 同候选全本地参考与路由轨迹校验；C++ selector 同 US2 | 缺块、错序、重放、越界行数、取消 | 同 US2 | DI / 本 Spec 的 evidence | plan 阶段登记 |

### Edge Cases

- 远端角色未就绪、超时、崩溃或退出：本次执行进入终态并清理；有界重试；不得静默改为全本地后仍报告为 EP 结果。
- 取消发生在派发后、返回前：迟到结果不推进旧状态，也不污染新请求。
- 重复、迟到、错误绑定、错误专家归属或越界几何：拒绝且不合并。
- 空路由：该层没有选中远端专家时不发布数据对象，只保留有界控制。
- 单卡争用：两角色共用一张 GPU，排队与同卡等待单独记录，不归因为网络或协议开销。
- 数值分歧：EP 与全本地在同一 profile 下出现任何 token 差异即验收失败，保留首个分歧位置与两侧工件。
- 远端贡献为零或交换次数为零：该轮不计为 EP 性能结果。
- 显存、内存或磁盘不足：准入拒绝并报告具体边界，不静默降档。
- GPU 不可访问：报告未满足前置，不启动运行。

## Requirements *(mandatory)*

### Functional Requirements

- **FR-001 — Scope and frozen subject.** The Spec MUST cover only expert parallelism (EP) for Qwen4-35B-A3B `UD-IQ4_XS` on one RTX 2080 Ti 11 GiB host with 32 GB system memory. TP、PP、Hybrid、其他模型、Repo 模式、MTP/投机解码、视觉输入和超出冻结 workload 的上下文不在范围。模型身份以 `Experiments/recipes/qwen4-35b-a3b-ud-iq4-xs.json` 的两片文件名、字节数、SHA-256 与 tokenizer 摘要为准。
- **FR-002 — Baseline and candidate identity.** The work MUST start from `Experimental@e7e97749a…` and record candidate identity per run. 每轮记录源提交、Waf 产物摘要、后端工件与补丁摘要、权重摘要、拓扑与配置摘要；工作树差异在开始时登记。
- **FR-003 — EP-2 layout and frozen remote work.** EP MUST keep attention, KV, routing, shared experts, sampling and original-order reduction on the main role, and restrict the expert role to the plan-bound routed experts. 跨角色激活、专家 ID 与贡献只经 NDNSF/NDN 受保护对象；同层同远端角色合并派发；比较性能时冻结远端层、专家集合与派发门槛；远端贡献为零的运行不计为 EP 结果。
- **FR-004 — Naming, security and execution-binding invariants.** The optimization MUST preserve Producer naming, signature and trust, authorization, digests, request/attempt/epoch/layer binding, original route-slot order, single shared-expert contribution, cancellation and retry semantics. 不得为性能跳过验证、降低保护、改变 wire 身份或改用进程内/共享内存旁路；测试专用钩子不得进入生产路径。
- **FR-005 — Measurement boundaries.** Every formal run MUST report cold and warm TTFT, warm decode throughput, token interval P50/P95/P99, per-exchange Interest/Data counts and wire bytes, NDN round trip, wait, whole-card VRAM peak, process and system memory, and cleanup. 冻结 `4096/512`、3200 槽快档 profile 与输入 token IDs；decode 吞吐按第 1 到第 512 个 token 的 511 个间隔计算；诊断、追踪和参考比较不计入正式计时。
- **FR-006 — Performance target.** EP-2 warm decode median MUST reach at least 90% of the matched all-local median, EP warm TTFT MUST NOT exceed the matched all-local TTFT by more than 10%, and each exchange MUST need at most one serial NDN round trip per direction. 达不到时保留首个失败边界与实测上限，不得放宽判据、减少远端工作或更换 profile。
- **FR-007 — Ownership of changes.** Optimizations MUST live in NDNSF-owned C++ (Core, DI, adapters) and be verified by production C++ targets with C++ fixtures and oracles. 对外部后端（Strata）源码的改动须先以源码或实测证据说明自有组件为何不足、列出范围与兼容影响并取得用户批准；Python 只做编排。
- **FR-008 — Generality.** Optimization eligibility MUST NOT depend on the model name, a fixed layer index or a fixed expert set. 用非 Qwen4 的 toy 专家和不同形状、端口验证公共机制；结论限于已测资产、设备与网络组。
- **FR-009 — Failure, cancellation and recovery.** Late, duplicate, misbound, wrong-owner, over-geometry, cancelled, timed-out and remote-unavailable cases MUST end in an explicit rejection or terminal state with bounded retry. 运行后不得残留进程、私有网络、接口、租约或派生缓存。
- **FR-010 — Input authority, preparation and storage.** Weights and derived material MUST come from tracked recipes or reproducible generators with digest checks. 缺失或损坏的输入显式拒绝并报告；不得把开发者 HOME、临时目录或历史结果当作隐藏输入权威；按实际文件系统预算磁盘、内存与显存，实验结束后按允许清单清理并记录。
- **FR-011 — Execution gates.** Shared-mechanism changes MUST pass focused C++ checks and an installed small-model CPU cold/warm run before any 35B GPU run. 同一候选同一时刻只有一个活动实验主体；正式运行保持正常签名保护设置，不修改宿主或 WSL 网络参数。
- **FR-012 — Code-aware audit before formal validation.** A code-aware audit of the actual production call paths and effective configuration MUST pass before formal validation. 审计覆盖接口、命名、wire、授权、生命周期、构建/链接注册、测试注册与 oracle；未解决的语义、架构、安全、接线或证据缺口阻断验收；行为相关改动后复审。

### Key Entities *(include if feature involves data)*

- **EP role** — 主角色或专家角色；各自的设备、进程、租约与受保护对象。
- **Remote expert binding** — 层、专家 ID 集合、派发门槛、参与者与几何上限。
- **Dispatch / return object** — 激活行、专家 ID、贡献行、原路由槽。
- **Exchange** — 一次派发加一次返回；每方向的根与分段、Interest/Data 数与线上字节。
- **Generation session** — 模型身份、会话与执行身份、token 位置、KV 与循环状态、释放条件。
- **Frozen profile** — 槽数、换入策略、KV 精度、线程、上下文、块大小与输入 token IDs。
- **Candidate identity** — 源提交、安装与产物摘要、后端工件与补丁摘要、权重摘要、拓扑与配置摘要。

## Success Criteria *(mandatory)*

### Measurable Outcomes

- **SC-001 — Bitwise EP equivalence.** Every EP-2 round MUST match the same-candidate all-local reference on all 512 output tokens, finish reason and state progression, and each remote contribution MUST be merged by its original route slot at the frozen tolerance. 历史回执为逐位一致（`mismatches: 0`，`tokens_sha256 fc6fa3b4…`）；缺步、长度差、错配、NaN/Inf、错误 Producer/轮次/角色或不完整状态使验收失败；远端交换与贡献数须大于零并与路由记录相符。
- **SC-002 — Decode ratio to OneProvider.** Across at least three paired boots in alternating order, the EP-2 warm decode median MUST be at least 90% of the matched all-local median on the frozen `4096/512` fast profile. 历史起点为 48.888 对 60.596 tok/s（80.7%）；报告每对数值、比值与区间；不得出现可复现的 P95 回退超过 5% 或整卡显存峰值增加超过 5%。
- **SC-003 — Time to first token.** EP warm TTFT MUST NOT exceed the matched all-local warm TTFT by more than 10%. 历史回执为 6.759 s 对 6.776 s；真实 EP 预填充启用后同时报告每层每块的派发与返回几何。
- **SC-004 — Handoff round trips.** Each exchange MUST need at most one serial NDN round trip per direction, and the paired round-trip P50 MUST NOT exceed the frozen EP baseline. 历史回执为每方向 2 次串行往返（派发 3 Interest/3 Data，返 4/4）、往返 P50 4.944 ms；报告每 token 交换次数（历史 722 次/两轮）。
- **SC-005 — Attributable remaining gap.** The remaining gap to OneProvider MUST be decomposed into wait, round-trip latency, exchanges per token and same-card contention, each recomputable from the recorded receipts. 每项被保留的改动都要指出节省来自哪个测量项。
- **SC-006 — Boundaries and cleanup.** Negative, cancellation and recovery cases MUST have verified outcomes, every subprocess MUST exit non-forced, and no process, private network, interface, lease or derived cache MAY remain.
- **SC-007 — Stated limits.** Conclusions MUST be limited to the measured model, device, profile, topology and backend version. 不声称双 GPU、生产 EP 角色准入、TP/PP 或其他模型的收益。

## Assumptions

- 本机只有一张 RTX 2080 Ti，EP-2 的两个角色同卡；双 GPU 实卡验收不在本 Spec，单卡结果不外推到双卡。
- 90% 解码比值、TTFT 不超过 110% 和每方向至多 1 次串行往返是本 Spec 的验收阈值，属假设；用户可调整。
- 权重、Strata 重打包、隔离构建、本地 CUDA 12.8 副本与 `strata-ep` 已在 2026-12-10 清理中删除；2026-12-13 复核两片 GGUF、`strata-ep` 与 `cuda-12.8` 确实不存在。plan 阶段先做 readiness，再谈测量。
- GPU 可访问（2026-12-13 04:09 复核，纠正此前"GPU access blocked by the operating system"的记录）：`nvidia-smi` 报告一张 RTX 2080 Ti，driver 591.86，CUDA 13.1，11264 MiB，空闲约 9854 MiB，compute mode Default。此前失败来自写 Spec 那个会话的沙箱策略，不是宿主状态。
- 本机没有 `nvcc`，也没有 `/usr/local/cuda*` 工具链；只有 `/opt/onnxruntime/lib` 的 CUDA 12 运行库与 ORT CUDA provider。重建隔离 `strata-ep`（含 `remote_expert_opt.cu`）前必须先补工具链，plan 阶段登记该前置。
- 整机内存 31 GiB（可用约 28 GiB）；FR-001 的"32 GB system memory"按宿主实际 31 GiB 理解。
- 在本机运行 35B 是用户本次的明确决定；AGENTS.md 默认本机只跑 Qwen 0.6B/4B，权重放在声明的缓存根并在 Spec 结束后按允许清单退役。
- EP 角色经生产 Request/ACK/Selection 准入不在本 Spec；本 Spec 的性能结论只覆盖"生产受保护传输 + 隔离后端 EP 钩子 + 测试桥接"的路径，不构成生产 EP 能力声明。
- 隔离 Strata 的 EP 源码范围以 T012 已有补丁（`strata-ep-fast-overlap.patch`，SHA-256 `52f6b374…`）为起点；超出该范围的外部改动须另行批准。
- 现有 EP 原型源码、补丁与编排脚本位于开发者目录 `/home/ndn/ndnsf-qwen4-local/t012-expert-placement-C7F5LWHM/real-ep-decode-alhzO4DT`，不是受跟踪输入；继续使用前须把最小可复用输入或生成器移入其归属目录。
- 根分区当前可用约 95 GB；重新准备两片权重约需 32 GB，派生材料另计，plan 阶段按实际文件系统核算。

[Spec 282 T012 实验记录](../282-qwen4-35b-a3b/evidence/initial-exploration.md#t012-3200-槽快档正确性修复与-ndnep-性能优化spec282-分支) · [模型配方](../../Experiments/recipes/qwen4-35b-a3b-ud-iq4-xs.json)
