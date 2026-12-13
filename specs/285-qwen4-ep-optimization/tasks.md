# Spec 285 Tasks

**Execution Progress** 2026-12-13 04:20 -06:00。`spec285` 分支已从 `Experimental@e7e97749a` 创建；spec.md、checklists、plan.md 已就位。环境只读复核完成：GPU 可访问，但权重、CUDA 工具链、`strata-ep`、provider profile 的 `trunk.gguf`/`model-cache` 全部缺失，尚无任何可运行候选。

| ID | 依赖 | 状态 | 证据 | 剩余项 |
| --- | --- | --- | --- | --- |
| T01 | — | DONE | [evidence/T01-readiness.md](evidence/T01-readiness.md)：权重、CUDA 12.8、Strata `667f2ac8…`、pack 与 trunk 摘要、GPU 冒烟 | EP 编排脚本需移入 `Experiments/qwen4-ep/`（T02 前置） |
| T02 | T01 | DONE | [evidence/T02-us1-baseline.md](evidence/T02-us1-baseline.md)：三组交替配对，暖轮解码 53.20 对 60.99 tok/s（87.2%），逐位一致，清理干净 | SC-005 差距分解并入 T03 |
| T03 | T02 | DONE（实测上限） | [evidence/T03-hotspot.md](evidence/T03-hotspot.md)：两次 Core 改动回退；分解显示剩余差距主要是同机争用与发布侧开销；87.2% 未达 SC-002 的 90%，按 spec 保留上限与分解 | 无安全可隔离改动；后续若要继续需先取得 bounded-manifest 契约变更批准 |
| T04 | T03 | IN_PROGRESS | [evidence/T04-prefill-feasibility.md](evidence/T04-prefill-feasibility.md)：块级帧已实现并通过 3 个聚焦用例（`0331a8843`），EP 回归无影响；fork 构建 `c664ce11…` 与被测候选逐 token 一致；按行帧助手已移除（fork `dab4fdb78`） | 块协议已端到端验证：probe 自驱块交换（`cd8225765`）+ 引擎侧块帧（fork `3877c3311`、probe `cb1ff4731`），用 fork 二进制跑冻结 4096/512 两轮，token 与单帧候选逐位一致（暖轮 50.85 vs 53.20 tok/s，块帧在单行解码约多 4% 开销）；块作业已可用（fork `56d86dbb1`）：两次失败的根因是块选择把驻留判定写反（`if (resident) continue;` 应为 `if (resident != relay.requested) continue;`），修正后 444 个块正常派发、token 与冻结参考逐位一致（暖轮 50.81 tok/s）；但已确认预填充计算根本不经过 helper：`generate.cpp` 里 prefill_helpers 只是 prompt 路径的专家来源（受 STRATA_PREFILL_HELPER_SOURCE 门控），预填充计算走 strata::prefill::Prefill 的融合内核、从不调用 RemoteExperts::begin/finish；接缝与输入/输出两侧均已明确（lm_experts 的 ids_h/w_h/cnt/off/uniq/resident 与 moe_scatter_add 分组累加）；管道已落地（fork `ff6410beb`）；已确定本配置实际使用的预填充 walk 是 run_impl（run_layer_major 由 lm_prepare_chain 门控、本配置下关闭）；因此 relay 分支要加在 run_impl 的每层专家步骤里（选两个专家、取其条目去重行、用已验证的块作业派发、按该 walk 自己的分组累加 scatter 返回贡献），再跑 US3 验收 |
| T05 | T02–T04 | IN_PROGRESS | [evidence/T05-audit.md](evidence/T05-audit.md)：五 lane 审计已记录（含 FR-012 顺序缺口与契约限制），按允许清单清理已完成 | 待 T04 完成后复审并做最终证据汇总 |

批次划分与稳定出口见 [plan.md](plan.md#logical-batches)，本文件不重复定义。

## T01 — Readiness：补齐可运行候选与受跟踪输入

**FR**：FR-010、FR-002、FR-011（前置部分）。

**目标**：让 US1 能在同一候选上运行，而不是依赖开发者 HOME 的历史产物。

**步骤**：

1. 按 pinned revision `252c8a4e6592fd0e6e9a603f0230eb55eddcbe5c`（`unsloth/Qwen4-35B-A3B-GGUF` → `UD-IQ4_XS/`）下载两片权重到声明的缓存根，逐片核对 `Experiments/recipes/qwen4-35b-a3b-ud-iq4-xs.json` 的字节数与 SHA-256；缺片或摘要不符必须显式失败。
2. 安装 CUDA 12.x 工具链（`apt` 只有 10.1，不可用于 arch 75-real 的 Strata 构建），登记版本与安装位置。
3. 从 Strata `3f72fa2` + EP 补丁 `strata-ep-fast-overlap.patch`（`52f6b374…`）重建 `strata-ep`，记录 build 目录、目标数与产物摘要。
4. 重新生成 Strata provider profile：补齐 `trunk.gguf` 与 `model-cache` 下的专家分片，使 `pack/` + `expert-profile.bin` + `trunk.gguf` 完整，并登记 profile digest。
5. 把最小可复用输入移入归属目录（EP 补丁、编排/基准脚本、冻结 profile、输入 token IDs、生成器），登记摘要；开发者 HOME 不再作为输入权威。
6. 记录候选身份：源提交、Waf 产物摘要、后端工件与补丁摘要、权重摘要、拓扑与配置摘要、开始时工作树差异。

**判据**：上述每项都有可复核摘要；一次接线级自检通过；磁盘预算按实际文件系统核算并记录峰值与保留量。

**负例**：权重缺片、摘要不符、GPU 不可访问、工具链缺失 → 明确失败类别，不启动大模型运行。

## T02 — US1：同一候选上的 EP-2 与全本地配对基线

**FR**：FR-001–003、FR-005、FR-010。**SC**：SC-001、SC-006。

**步骤**：

1. 在同一候选上各启动一次全本地（OneProvider 布局）与 EP-2（主角色 + 一个专家角色），跨角色数据只经两个 NFD 的受保护 NDN 对象。
2. 各跑两轮冻结 `4096/512`（3200 槽快档 profile）；两轮 512 个输出 token 与冻结独立参考逐位一致。
3. 记录冷/暖 TTFT、暖轮解码吞吐、token 间隔 P50/P95/P99、每次交换的 Interest/Data 数与线上字节、NDN 往返、等待、整卡显存峰值、进程与整机内存。
4. 记录清理回执：所有子进程非强制退出，无残留私有网络、接口、租约或派生缓存。

**判据**：SC-001 逐位一致且远端交换与贡献数大于零；测量项与清理回执可复算。

**负例**：远端贡献为零或交换次数为零的轮次不计为 EP 结果。

## T03 — US2：把每次交换压到每方向 ≤ 1 次串行往返

**FR**：FR-004、FR-006–009、FR-011。**SC**：SC-002、SC-004、SC-005。

**设计绑定（有界源码核查已完成，见 [evidence/T03-hotspot.md](evidence/T03-hotspot.md)）**：

- 热点 owner：`ndn-service-framework/ServiceProvider.cpp` 批量取数状态初始化中的
  `state->initialWindowSize = state->manifest ? 1 : state->congestion.size();`。
  manifest 读把初始窗口压到 1，而拥塞窗口本身从 `INITIAL_WINDOW = 16` 起步；
  一次 EP 交换只有 3（派发）或 4（返回）个名字。
- 真正的门是**准入后再签发**：`ManifestProgress::allowVerifiedMembers()` 只在 root 验证通过后
  才把已预留的 page/segment 槽位放进 `ready`，注释明确写着“an unused tail is never issued”；
  因此仅放宽 `initialWindowSize` 不足以消除第二次往返。
- 目标改动方向：让已封存上界内的成员与 root 同时在途（推测签发），但只在已认证 root 之后准入；
  或改用 DI 已有的 `inlineFirstSegment` 让首段随 root 返回。两者都必须保持准入不变。
- 不变量：名字集合、授权范围、超时、取消与终态语义不变；bounded discovery 仍按封存上界预留，
  多余预留槽不得改变完成条件。
- 独立判据：受跟踪 C++ selector 断言一次 manifest 读的 root/page/segment Interest 在同一轮发出，
  并覆盖缺 root、错误 Producer、越界几何、迟到与重复 Data 的拒绝。
- 完成条件已核实：dynamic geometry 在 root 验证时把 `remaining` 重算为
  `1 + pageCount + sourceCount`，并假设“root 仍 outstanding、尚无成员完成”；
  推测签发后必须改为减去已完成的已验证成员，且超出 `verifier->sourceCount()` 的预留尾部
  必须取消且不阻塞完成。结果装配仍只取已验证范围，准入不变。
- `inlineFirstSegment` 单独不够：EP 负载需要 2（派发）或 3（返回）个 segment。
- 编码前仍需确认：证明用的 C++ selector 与负例集合。

**步骤**：

1. 冻结远端层、专家集合与派发门槛，使 EP 实际执行的远端工作量在比较中不变。
2. 每次只做一个可隔离改动，在同一候选上以交替顺序配对复测全本地与 EP-2，并把节省归因到具体测量项。
3. 触及 Core/DI 传输、wire 或生命周期的改动，先过聚焦 C++ selector 与已安装小模型 CPU 冷暖运行（FR-011），再进入 35B GPU 运行。
4. 报告配对收益、区间或失败边界；无收益或回退的改动不保留为默认。

**判据**：每方向 ≤ 1 次串行往返；EP 暖轮解码中位数 ≥ 匹配全本地中位数的 90%；配对往返 P50 不超过冻结的 EP 基线；剩余差距分解为等待、往返时延、每 token 交换次数与同卡争用。

**负例**：错误 Producer/轮次/角色、越界几何、迟到、重复、取消、超时、远端不可用 → 明确拒绝或终态，有界重试。

## T04 — US3：真实 EP 预填充合批

**FR**：FR-003、FR-005–006。**SC**：SC-003。

**步骤**：

1. 同一执行尝试内按层、按 512-token 块合批，把选中远端专家的完整专家组连同去重激活行一次派发。
2. 返回按原路由槽写回后再做原序加权归约；逐 token、逐块位置与槽位与全本地一致。
3. 记录 TTFT 与每层每块几何，并与同候选全本地对照。

**判据**：每个被选专家的全部位置与槽位都进入远端结果，同块没有剩余本地调用；输出与全本地参考一致。

**负例**：缺块、错序、重放、越界行数或取消 → 无效输入不推进计算，暂态被回收，未完成的预填充不产生 token。

## T05 — 审计、证据与清理

**FR**：FR-012、FR-010（清理部分）。**SC**：SC-006、SC-007。

**步骤**：

1. 正式验证前完成代码感知审计：接口、命名、wire、授权、生命周期、构建/链接注册、测试注册与 oracle；未解决的语义、架构、安全、接线或证据缺口阻断验收。
2. 在本 Spec 的 evidence 记录中写实际命令、候选身份、结果与首个失败边界；失败与回退保留原始回执。
3. 按允许清单清理本次自有派生材料（权重缓存、构建目录、运行 root），记录保留项、原因与退役条件，并测量清理后的可用空间。

**判据**：审计通过且证据可复算；无残留进程、私有网络、接口、租约或派生缓存；结论限定在已测模型、设备、profile、拓扑与后端版本。

## Dependencies & Execution Order

- T01 是硬前置：没有权重、工具链、`strata-ep` 与完整 provider profile，T02 无法开始。
- T02 必须在 T03 之前：没有同一候选上的配对基线，任何"接近 OneProvider"都不可验证。
- T03 的每次改动都要回到 T02 的同一测量边界复测。
- T04 依赖 T03 的交接路径与 T02 的参考。
- T05 在 T02–T04 之后统一进行，但 FR-012 的代码感知审计必须在**正式验证前**完成。
