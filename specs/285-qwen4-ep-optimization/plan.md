# Spec 285 实施计划：Qwen4-35B-A3B 专家并行（EP）性能优化

**Branch**: `spec285` | **Date**: 2026-12-13 | **Spec**: [spec.md](spec.md)

**Baseline**: `Experimental@e7e97749a6109d87f536d0b830b1bba627d14657`（`spec285` 由此创建，领先 `origin/Experimental@b51b5ee92` 一个提交）

## Summary

让 EP-2 的暖轮解码逼近匹配全本地（OneProvider）表现：先在同一候选上重建可复现的 EP-2 与全本地配对基线（US1），再针对每次专家交接的串行往返与层内阻塞做 NDNSF 自有 C++ 优化（US2），最后把 EP 扩展到真实预填充合批（US3）。验收阈值来自 spec.md：EP 暖轮解码 ≥ 全本地的 90%、TTFT ≤ 110%、每方向 ≤ 1 次串行 NDN 往返。

当前**没有任何可运行候选**：权重、CUDA 工具链、`strata-ep`、Strata provider profile 的 `trunk.gguf` 与 `model-cache` 全部缺失。因此本计划的第一批是 readiness，不是测量。

## Verified environment（2026-12-13 只读复核）

| 项目 | 事实 | 影响 |
| --- | --- | --- |
| GPU | 1× RTX 2080 Ti，driver 591.86，CUDA 13.1，11264 MiB，空闲约 9854 MiB | EP-2 两角色同卡；双卡验收不在范围 |
| 内存 / 磁盘 | 31 GiB（可用约 28 GiB）；根分区可用 95 GB | 权重 32 GB + 派生材料，需按文件系统预算 |
| 网络 | `huggingface.co` 200、`modelscope.cn` 200、`hf-mirror.com` 200、`developer.download.nvidia.com` 200 | 权重与工具链可获取 |
| 权重 | 两片 GGUF **不存在**；配方 `Experiments/recipes/qwen4-35b-a3b-ud-iq4-xs.json` 声明 20,516,282,464 + 11,520,258,240 B | T01 必须重新下载并按摘要校验 |
| CUDA 工具链 | 无 `nvcc`、无 `/usr/local/cuda*`；`apt` 候选只有 `nvidia-cuda-toolkit 10.1.243`（过旧）；只有 `/opt/onnxruntime/lib` 的 CUDA 12 运行库 | 重建 `strata-ep` 前必须补 12.x 工具链 |
| Strata 源码 | 存在于原型目录，git `3f72fa2`，已应用 EP 补丁（3 个 `.cpp` 修改 + 未跟踪 `ndnsf-ep-relay.hpp`） | 源码可复用，但 build 目录已删 |
| `strata-ep` / build 目录 | **不存在**；`build-sm75-gcc10` 只剩日志（151 个目标，CUDA arch 75-real，nvcc 12.8.93 + g++-10） | 必须从源码完整重建 |
| Strata provider profile | `pack/`（9.7 MB）与 `expert-profile.bin` 存在；`trunk.gguf` 与 `model-cache/` **不存在** | profile 不完整，需重新生成 |
| 原型脚本 | `run-real-ep.py`、`benchmark.py`、`check-relay.py`、`build.py`、`run-bench.sh`、补丁与配置均在开发者 HOME，**未受跟踪** | FR-010 要求把最小可复用输入移入归属目录 |
| 受跟踪测试入口 | `tests/integration-tests/exact-tensor-transport.t.cpp:3870` `Spec282SparseExpertTransport`（5 例）、`sparse-expert-relay.hpp`、`tests/wscript:2042` | C++ selector 与 harness 已在仓库 |

## Technical Context

**Language/Version**: C++17（NDNSF Core / DI / adapters）；Python 仅做编排与离线准备。

**Primary Dependencies**: NDNSF Core（`ServiceProvider` 受保护 exact Data）、NDNSF-DI（`NdnsfCollaborationDependencyIo`）、隔离 Strata（pinned `3f72fa2` + EP 补丁 `strata-ep-fast-overlap.patch` `52f6b374…`）、ONNX Runtime CUDA provider（仅用于受跟踪 C++ 探针，不参与 EP 数值路径）。

**Constraints**: 单卡 11 GiB；EP 角色间只经 NDNSF/NDN 受保护对象；不得为性能跳过验证或改用进程内旁路（FR-004）；外部 Strata 改动需先说明自有组件不足并取得批准（FR-007）。

## Blocking prerequisites（T01 必须先闭合）

1. **权重**：按 pinned revision `252c8a4e6592fd0e6e9a603f0230eb55eddcbe5c`（`unsloth/Qwen4-35B-A3B-GGUF` 的 `UD-IQ4_XS/`）下载两片，逐片核对配方中的字节数与 SHA-256。
2. **CUDA 工具链**：12.x（历史用 12.8.93）。`apt` 不可用，需 NVIDIA redist；登记安装位置与版本。
3. **`strata-ep`**：从 `3f72fa2` + EP 补丁完整重建（历史 151 目标，arch 75-real，g++-10）。
4. **Strata provider profile**：重新生成 `trunk.gguf` 与 `model-cache` 下的专家分片，使 `pack/` + `expert-profile.bin` + `trunk.gguf` 完整。
5. **受跟踪输入**：把最小可复用输入（EP 补丁、编排/基准脚本、冻结 profile 与输入 token IDs、生成器）移入归属目录，登记摘要；不得把开发者 HOME 当作输入权威。

## Logical Batches

| Batch | 任务 | Owner / 依赖 | 稳定出口 |
| --- | --- | --- | --- |
| B1 | T01 readiness | Ops / 安装入口 / Experiments 归属目录 | 权重、工具链、`strata-ep`、provider profile 与受跟踪输入齐备，逐项摘要登记；一次 `--help` 级接线自检 |
| B2 | T02 US1 配对基线 | 依赖 B1 | 同一候选各一次全本地与 EP-2，两轮 `4096/512`，512 token 逐位一致（SC-001），测量项与清理回执齐备（FR-005） |
| B3 | T03 US2 交接优化 | 依赖 B2；改动落在 NDNSF 自有 C++ | 每次交换每方向 ≤ 1 次串行往返（SC-004），配对比值与分解（SC-002/SC-005），无收益改动不保留 |
| B4 | T04 US3 真实 EP 预填充 | 依赖 B3 | 4096 输入 EP 预填充逐 token/位置/槽位一致，TTFT 与每层每块几何（SC-003） |
| B5 | T05 审计、证据与清理 | 依赖 B2–B4 | FR-012 代码感知审计通过；evidence 记录完整；按允许清单清理派生材料（SC-006/SC-007） |

## Verification order

1. T01 每项输入的摘要校验（缺片、摘要不符、GPU 不可访问必须显式失败，不启动大模型）。
2. 受跟踪 C++ selector：`exact-tensor-transport --run_test=Spec282SparseExpertTransport/*`（5 例）——证明受保护交换路径在当前树仍成立。
3. **FR-011 门禁**：涉及 Core/DI 传输、wire 或生命周期的改动，先过聚焦 C++ 检查与已安装小模型 CPU 冷暖运行，再进入 35B GPU 运行。
4. **FR-012 门禁**：正式验证前完成代码感知审计（接口、命名、wire、授权、生命周期、构建/链接注册、测试注册与 oracle）。
5. 正式配对：同一候选、同一冻结 profile、交替顺序；只使用同计时边界的配对比值。

## Risks and stop conditions

- **磁盘预算**：权重 32 GB + 工具链 + Strata 构建 + 派生 profile（历史 prepare 记录 24 文件 / 21.6 GB）。开始前按实际文件系统核算峰值与保留量；不足时报告最大占用者并停止。
- **外部依赖**：Strata 改动属外部库，超出既有补丁范围必须先取得用户批准（FR-007）。
- **本机运行 35B**：AGENTS.md 默认开发机只跑 Qwen 0.6B/4B；spec.md 已登记这是用户本次的明确决定，权重放在声明的缓存根并在 Spec 结束后按允许清单退役。
- **生产 EP 角色**：Request/ACK/Selection 准入不在本 Spec；结论不构成生产 EP 能力声明。
- **历史回执不可逐字节复算**：当前 `sparse-expert-relay.hpp`（`fbb68663…`）与 `exact-tensor-transport.t.cpp`（`9c5bbe76…`）与 T012 回执摘要不同，US1 必须在当前候选上重测。
