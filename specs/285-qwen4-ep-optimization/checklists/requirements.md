# Specification Quality Checklist: Qwen4-35B-A3B 专家并行（EP）性能优化

**Purpose**: 验证 spec.md 在进入 `/speckit-clarify` 或 `/speckit-plan` 前的完整性与质量
**Created**: 2026-12-13
**Feature**: [spec.md](../spec.md)

## Content Quality

- [x] No implementation details (languages, frameworks, APIs)
- [x] Focused on user value and business needs
- [x] Written for non-technical stakeholders
- [x] All mandatory sections completed

## Requirement Completeness

- [x] No [NEEDS CLARIFICATION] markers remain
- [x] Requirements are testable and unambiguous
- [x] Success criteria are measurable
- [x] Success criteria are technology-agnostic (no implementation details)
- [x] All acceptance scenarios are defined
- [x] Edge cases are identified
- [x] Scope is clearly bounded
- [x] Dependencies and assumptions identified

## Feature Readiness

- [x] All functional requirements have clear acceptance criteria
- [x] User scenarios cover primary flows
- [x] Feature meets measurable outcomes defined in Success Criteria
- [x] No implementation details leak into specification

## Notes

- 校验方式：逐项对照 spec.md。`No implementation details` 与 `technology-agnostic` 按项目模板解释——`spec-template.md` 要求 Acceptance Evidence Contract 登记真实生产入口与 C++ selector，所以保留入口、selector 与路径，不写实现步骤；SC 只写可测指标（比值、TTFT、往返数、P50、清理），不写实现。
- 文档语言按 constitution 1.4.0：节标题、FR/SC 标题与 ID、状态词、路径与哈希保持英文，叙述用中文。
- 没有 `[NEEDS CLARIFICATION]`。以下决定按 AGENTS.md 的"不因设计岔路停摆"由本 Spec 作出并登记在 Assumptions，用户可覆盖：
  1. 验收阈值为 EP 暖轮解码 ≥ 匹配全本地的 90%、TTFT ≤ 110%、每方向 ≤ 1 次串行往返。
  2. 范围限定单张 2080 Ti；双 GPU 实卡验收不在本 Spec。
  3. EP 角色的生产 Request/ACK/Selection 准入不在本 Spec，结论不构成生产 EP 能力声明。
  4. 隔离 Strata 的改动以 T012 已有补丁为起点，超出范围须用户批准。
- 文档级静态核对（只读，无构建、无运行、无实验；不产生 `STATIC_PASS`/`BUILD_PASS`/`DONE`）：

  | Lane | Status | Files / symbols | Query or check | Findings |
  | --- | --- | --- | --- | --- |
  | `production entry/callers` | `covered` | `ndn-service-framework/ServiceProvider.cpp:7719`、`common.cpp:1173`、`segment-manifest.hpp:35`、`NDNSF-DistributedInference/cpp/ndnsf-di/NdnsfCollaborationDependencyIo.cpp:1111`、`NativeExecutionPlanJson.cpp`、`gguf-strata-session.cpp` | `grep -rn "startVerifiedManifestAuthenticatedExactData\|max_source_segments\|tryFastValidateData\|GgufStrataSession"` | 生产 EP 交换与计划几何存在；没有生产 EP 角色，已在 FR-003 与 Assumptions 标明 |
  | `implementation and wire` | `covered` | `ServiceProvider.cpp`、`common.cpp/.hpp`、`NdnsfCollaborationDependencyIo.cpp`、`dataflow-types.hpp` | `git show --stat 6064d1978`；`grep "set_always_publish\|alwaysPublish\|SparseExpert"` 于 `NDNSF-DistributedInference` | 后端侧 EP 钩子不在仓库（`No matches`），属隔离 Strata 与测试桥接；已登记为 prototype |
  | `test/harness/oracle` | `covered` | `tests/integration-tests/exact-tensor-transport.t.cpp:3870`（`Spec282SparseExpertTransport` 5 例：3929、5793、7851、7876、7898）、`sparse-expert-relay.hpp`、`tests/wscript:427` | `grep -n "BOOST_AUTO_TEST_SUITE\|BOOST_AUTO_TEST_CASE"`；`sha256sum` 两文件对比 T012 回执 | 当前两文件摘要与 T012 回执不同（`fbb68663…` 对 `48fd1043…`，`9c5bbe76…` 对 `8173f2c1…`），历史回执不能逐字节复算，已写入 US1 |
  | `build/source closure` | `covered` | `tests/wscript:2042`（`exact-tensor-transport`）、`:427`（`message-validator-trust-tests`） | `grep -n "exact-tensor-transport\|message-validator-trust" wscript tests/wscript` | 本次无代码改动，无新增 target；实现批次的 definition map 留待 plan/tasks |
  | `migration/evidence` | `gap` | `/home/ndn/ndnsf-qwen4-local/t012-expert-placement-C7F5LWHM/real-ep-decode-alhzO4DT` | `ls`、`du -sh`、查找权重/`trunk.gguf`/`strata-ep`/`cuda-12.8` | 权重、Strata 重打包、隔离构建、`strata-ep` 与本地 CUDA 副本已删除；原型源码与补丁只在开发者 HOME，未受跟踪。已转为 FR-010 与 Assumptions 的前置，不在此处关闭 |

- 未执行：任何构建、测试、MiniNDN、GPU 或模型运行。本 Spec 阶段只写文档。
- 2026-12-13 04:09 只读复核（无构建、无运行）：`nvidia-smi` 可用，一张 RTX 2080 Ti，driver 591.86，CUDA 13.1，11264 MiB，空闲约 9854 MiB；spec.md 原先记录的 `GPU access blocked by the operating system` 已更正为"GPU 可访问，失败来自写 Spec 会话的沙箱"。同次复核确认：两片 GGUF、`strata-ep`、`cuda-12.8` 不存在；本机无 `nvcc`/`/usr/local/cuda*`；`strata-ep-fast-overlap.patch` 仍为 `52f6b374…`；`sparse-expert-relay.hpp` 与 `exact-tensor-transport.t.cpp` 仍为 `fbb68663…` 与 `9c5bbe76…`（与 T012 回执不同）。
