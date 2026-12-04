# Spec 273 · P0 决策与批准状态（对齐 plan §2）

> D1–D6 是旧官方 FP8／FP4 + Repo 候选的决定。当前 [Spec 273](../spec.md) 采用
> `IQ2_XXS` 与配套 `IQ4_NL` Engram、预置文件和同节点专家分层，按 [C16](../contracts/deepseek-v41-full.md#c16-moe) 执行。

> 历史分支 `spec273` @ `bc42d478`。该历史提案的决策内容见 [原全量计划](../../../results/spec273-canonical/scope-before-local-toy/plan.md#2-p0-需要冻结的输入) §2 的 D1–D6。本文件记录
> P0 状态、实测约束、待批准事项与证据链接，避免重复定义。2026-11-29 21:56–21:58 计划/规格/数据模型
> 已由并发工作区更新，本文件按更新后的 §2 对齐，不保留与之冲突的旧几何推荐（旧稿 G2-6 等分 3-way 已由 plan §2
> 以“等分 degree 1/2/4/8、3+3 与 2+3 退出”否决）。

## 1. D1–D6 状态

| ID | 决策（plan §2） | 推荐 | 状态 | 实测约束（T06） | 需批准 |
| --- | --- | --- | --- | --- | --- |
| D1 | Engram 处置 | host-gather + 节点内同 inode 共享映射，保留官方表与尺度 | 已记录；**待批准**（触及 272 C5） | 首次装载 203.07 GB 单流约 **32–34 min**（/project NFS ~105 MB/s）；热态 gather 应 <1 ms/层，待真实表复测 | 用户/团队 |
| D2 | 多发布协议 | C11：meta part + N 重量 part，单 Repo；对象键表 v2 | 已记录；**待批准**（wire/schema） | — | 团队 |
| D3 | 全量几何 | 按当次合格 allocation 选闭合 cut、合法 rank 与预算；首个 cut20；**等分 degree 仅 1/2/4/8**，`3+3`/`2+3` 退出 | 已记录；**待确认** | PCIe Gen4 节点实测 ~20–25 GB/s，不支持按 Gen5 激进估算 | 部署 Owner + adapter |
| D4 | 量化内核路径 | ONNX adapter + ORT custom op + C++ CUDA 内核 | 已记录；**工具链待决** | ORT 1.26 API 具备（`RegisterCustomOpsLibrary[_V2]`、`KernelContext_GetGPUComputeStream`、`KernelDefBuilder::SetExecutionProvider`）；本机/Tiger 登录/候选 SIF **均无 nvcc** → 需“/project 装 CUDA toolkit”或“进入基座 SIF”二选一 | 团队 |
| D5 | 发布吞吐/预算 | 发布与请求解耦（独立会话 + 多 part 并行 + journal 续跑）；`bootstrap_ms` 不动 | 已记录；待批准 | 盘不是主瓶颈（105 MB/s），瓶颈在加密/签名/NDN 路径（272 实测 7.5 MB/s） | 团队 |
| D6 | 混合放置 | 优先 Engram host-gather，同节点本地 inode，按 pinned buffer 上限流转；专家流式仅离线 | 已记录；待批准（与 D1 一并） | Gen4 下专家流式 4.5 GB/token ≈ 180–225 ms，确认只能离线 | 用户/团队 |

## 2. T06 探针结果摘要（详见 `probes/t06-probes.md`）

- `/project` = NFS4.2：顺序写/冷读约 **105 MB/s**，页缓存热读约 11 GB/s。
- itiger11 RTX 5000 Ada：**PCIe Gen4 x16**、无 NVLink、驱动 560.28.03。
- 候选 SIF 内只有运行库与 `/opt/ndn-base/bin/{nfd,nfdc,ndnsec}`，**无 nvcc/CUDA 工具链**。
- 共享 mmap 在两进程间可工作，但 NFS 页缓存的 `smaps_rollup` 计数不可靠，需在真实表上用 PSS/cgroup/mincore 复测。

## 3. 批准与推进规则

- D1/D6 涉及 272 C5 边界，D2/D5 涉及 wire/部署契约，D3 涉及几何与 cut 裁决，D4 涉及构建工具链：
  均先记录，**未获批准前不进入依赖它们的实现**（T10a 可先做不依赖批准的 schema 设计与离线测试）。
- 若 10 分钟无异议，按 plan §2 推荐推进并在此记录假设；涉及破坏性/契约性变更仍需明确批准。
- 待补探针（依赖后续条件）：真实 203 GB 表首 touch/并行流/PSS、itiger01（H100）PCIe 与 pinned H2D
  （需 D4 工具链）、每 token gather 延迟（T23b/T24）、发布路径吞吐（T13）。
