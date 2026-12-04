# Spec 273 · T40a 第一切片回执：量化内核 ABI 表与覆盖审计

> 分支 `spec273`。实现 C15 的**可移植内核 ABI**（schema `ndnsf-di-quant-kernel-abi-v1`）与覆盖审计；
> 本轮不涉及 CUDA 编译/执行、ORT custom op 注册或实际内核（T40a 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-kernels.hpp/.cpp`（新增） | `DeepSeekV41KernelKind`（fp8_gemm/fp4_gemm/moe_experts/moe_routing/sinkhorn/swa_sink/engram_gather/act_quant）；`DeepSeekV41KernelAbi`（kernelId/domain=ndnsf.deepseek/opType/version/quant{weight,act,blockScale}/layout/sourceRevision/fallbackPolicy）；canonical JSON 严格 9 字段；`nativeValidateKernelAbiTable`（每 kind 恰一条、id/op 唯一、fallback 只能 none、layout 非空）；`nativeKernelCoverage`（观测 op type → kind 映射，未声明的 op 一律列入 uncovered，绝不默认覆盖） |
| `tests/unit-tests/spec273-kernel-abi.t.cpp`（新增） | 4 用例/47 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-kernel-abi` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-kernel-abi` | exit 0 |
| `./build/spec273-kernel-abi` | **4/4 cases、47/47 assertions PASS** |

覆盖：8 类完整表往返；重复 kind/id/opType、缺 kind、fallback=cpu、空 layout 拒绝；JSON 未知 schema/domain/未知字段拒绝；
覆盖审计对已映射 op 报告 covered，对未知 op 列入 uncovered（不假设覆盖）。

## 3. 边界（未完成）

- 无 CUDA 编译/注册/加载（需 D4 工具链决策：`/project` 安装 CUDA toolkit 或进基座 SIF）；
- 未绑定 prepared-metadata/catalog 的 `kernelAbi` 段与 Provider session 前校验；
- 未实现任何内核数值/覆盖实测（FP8/FP4 GEMM、MoE、Sinkhorn、SWA、Engram gather、动态激活量化）；
- 与真实图 op 清单的映射表仍待按官方导出建立。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447；
spec273：multi-publication 116、parallel-facts 45、resource 32、parallel-catalog 25、publication-transport 16、
tp-slices 246、host-module 43、carried-state 46、kernel-abi 47，全部通过。

## 5. 第二切片：catalog 绑定 kernel ABI（2026-11-30）

**变更**：
- `nativeKernelAbiTableJson` / `nativeParseKernelAbiTable`：canonical 表 JSON
  （schema `ndnsf-di-quant-kernel-abi-table-v1`，`kernels[]`，每条 record 字段 + `kernelKind`）；
- `NativeRequestCatalog` 新增 `kernelAbi` 字段；`loadImpl` 解析 root `kernel_abi`：
  仅 DeepSeek V4.1 路由接受、严格校验（未知 kind/重复/缺字段/坏 schema 均拒绝），
  **量化 catalog（quantizationSubtype ≠ none）缺少 `kernel_abi` 时 fail-closed**；
  CPU/FP32 旧 catalog 不带该段时行为/身份不变（272 全部回归通过）。

**实测**：`spec273-kernel-abi` **5/5 cases、69/69 assertions PASS**（新增表 JSON 往返、未知 kind/missing kind/
重复 kind/错误 schema 负例）；272 catalog/execution/stored-model/whole-region/split 回归全过。

**仍缺**：Provider session 前校验库/driver/arch ABI（T40d）、CUDA 编译注册加载与实际内核数值（D4 工具链）、
真实图 op 清单的映射表。
