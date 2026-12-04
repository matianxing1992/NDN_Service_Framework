# Spec 273 · T20b 第一切片回执：tensor-degree 声明与校验

> 分支 `spec273`。catalog 现在解析/校验 `tensor_degrees` + `rank_artifact_digests_by_role`，
> 多 rank 计划仍 fail-closed 直到计划构建器实现；degree=1 路径逐字节不变。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `deepseek-v41-catalog.hpp` | 新增 `DeepSeekV41TensorDegrees{degree, artifactDigestsByRankRole}` 与 `nativeDeepSeekTensorDegrees(facts, splitter, roles)` 声明 |
| `deepseek-v41-catalog.cpp` | 解析可选 `tensor_degrees`（uint）与 `rank_artifact_digests_by_role`（rank role `base#rank` → 单份 digest 数组）；degree 1 时 rank role 即 base role；校验 degree ∈ facts v2 `legalDegrees`、每 rank 恰一份合法 digest、rank 覆盖完整；`requireKeysExcept` 允许这两个可选键；构建布局时调用解析器，`degree>1` 显式 `DEEPSEEK_MULTI_RANK_PLAN_UNSUPPORTED`（不产生错误 plan） |
| `tests/unit-tests/spec273-deepseek-parallel-catalog.t.cpp`（新增） | 5 用例/25 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-deepseek-parallel-catalog` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-deepseek-parallel-catalog` | exit 0 |
| `./build/spec273-deepseek-parallel-catalog` | **5/5 cases、25/25 assertions PASS** |

覆盖：缺省声明 → degree 1 且无 rank 表；degree 1 + 每 role 一份 digest；degree 2/4/8 + facts v2 解析出对应 rank role；
facts v1 + degree>1 拒绝；非法 degree（3/0）拒绝；缺 rank/多 digest/非 digest/无 degree 的 rank 表均拒绝。

## 3. 边界

- **仅校验层**：多 rank 计划构建（stageLayout units、per-rank artifact、SUM/partial、hybridPlan）仍待 T20b 后续切片；
  当前 degree>1 明确 fail-closed，不会静默退化为单 rank。
- 失败消息与既有 272 测试兼容（`unknown field '…' in 'splitter'`），`spec272-deepseek-execution` 1769/1769 恢复通过。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、`spec272-deepseek-execution` 1769/1769、`spec272-deepseek-stored-model` 3629/3629、
`spec272-whole-region-stateful` 2447/2447；spec273 各目标全过（multi-publication 116、parallel-facts 45、resource 32、
parallel-catalog 25、publication-transport 16）。

## 4. 第二切片：rank-stage 计划投影（2026-11-30）

**新增**：`DeepSeekV41RankStagePlan` + `nativeBuildDeepSeekRankStagePlan(facts, degree, baseRole,
sourceLayers, artifactDigestByRankRole, partialSlot, outputSlot)`：
- 每个 rank role（`<base>#<rank>`）一个 `CALL_SUBGRAPH` step，绑定各自的一冻结 artifact digest 与完整层区间；
- 一个接收 `SUM` step（`<base>/sum/0`）汇总各 rank partial（`REMOTE_STEP` 输入，显式 producerStepId/SlotId）；
- 每个 rank 一条 step-bound `RANK_PARTIAL` 依赖（唯一 keyScope）；
- 校验：degree 必须在 facts legal degrees 且可切片；每 rank 恰一个 sha256 artifact、digest 不重复；
  partial/output 同名、非空 dtype/shape；层区间合法；缺失/重复 artifact、非法区间均拒绝。

**实测**：`spec273-deepseek-parallel-catalog` **6/6 cases、89/89 assertions PASS**（degree 4：4 个 call step +
1 个 SUM、4 条依赖、rank role/artifact/层区间正确；缺 artifact、重复 digest、槽名不一致、非法区间拒绝）。

**边界**：该投影尚未由 `buildDeepSeekV41CatalogLayout` 采用（catalog 仍对 degree>1 fail-closed），
需真实 per-rank ONNX artifact 与 SUM 语义接入后才可放开。

## 5. 第三切片：rank artifact 摘要唯一性（2026-11-30）

**变更**：`nativeDeepSeekTensorDegrees` 现在拒绝两个 rank role 复用同一个 artifact digest
（每个 rank 执行不同 weight slice，重复 digest 等于同一份权重跑两次）；正例夹具改为每 rank 使用不同
十六进制 digest。

**实测**：`spec273-deepseek-parallel-catalog` **6/6 cases、90/90 assertions PASS**——新增重复 digest 负例；
degree 1/2/4/8 正例与其余负例保持通过。

## 6. 第四切片：SUM 归入已声明 rank unit（2026-11-30）

**修正**（审计 AUD-66872c2a #2）：
- SUM step 的 `unitId`/`stepId` 从**未声明**的 base role 改为最后一个已声明 rank role（`<base>#N-1`）；
- 该 rank 自己的 partial 贡献改为 `LOCAL_STEP`（本 unit 内产生，不建依赖），其余 rank 仍 `REMOTE_STEP` +
  `RANK_PARTIAL` 依赖；依赖数 = degree-1；
- 测试新增完整 `NativeExecutionPlan` 封存校验（v2、`stageLayout` 单 stage、`tensorDegree=4`），
  `validateSteps()` 通过——此前会因 SUM 单元未声明被拒。

**实测**：`spec273-deepseek-parallel-catalog` **6/6 cases、92/92 assertions PASS**。

**仍缺**：catalog 仍 degree>1 fail-closed（需真实 per-rank artifact 与 T20c）；worker 的 SUM 仍走宿主
`sumTensorBundleViews`，CUDA 归约未接；`kernel_abi` 未接 ORT session。
