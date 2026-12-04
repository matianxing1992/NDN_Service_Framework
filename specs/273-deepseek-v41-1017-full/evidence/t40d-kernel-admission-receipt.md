# Spec 273 · T40d 第一切片回执：Provider session 前 kernel ABI 准入

> 分支 `spec273`。实现 C15 的“session 创建前校验库、设备和 driver ABI”判定：
> 覆盖率、库 digest、CUDA 架构、build/driver 身份全部满足才准入；任何一项缺失即 fail-closed，
> 不允许静默回退到通用 CPU 浮点路径。尚未接入 Provider 实际 session 创建（T40d 后续）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-kernel-admission.hpp/.cpp`（新增） | `DeepSeekV41ProviderKernelIdentity{cudaArchs, libraryDigest, buildId, cudaDriverVersion}`、`DeepSeekV41ExpectedKernelIdentity{cudaArchs, libraryDigest}`、`DeepSeekV41KernelAdmission{admitted, failureCode, uncoveredOpTypes}`、`nativeAdmitProviderKernelAbi(...)` |
| 判定 | 观测图 op 必须全部映射到已声明 ABI（否则 `KERNEL_ABI_UNCOVERED_OP` 并列出 op）；空观测图拒绝；库 digest 必须为 sha256 且等于 sealed 期望（`_DIGEST_INVALID`/`_DIGEST_MISMATCH`）；buildId/driver 必须存在；Provider 架构须与期望架构相交（`_ARCH_MISSING`/`_ARCH_INCOMPATIBLE`） |
| `tests/unit-tests/spec273-kernel-abi.t.cpp` | 新增 1 用例（6 用例/82 断言总量） |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-kernel-abi` | exit 0 |
| `./build/spec273-kernel-abi` | **6/6 cases、82/82 assertions PASS** |

覆盖：完整表 + 合法 Provider 准入；未知 op → `UNCOVERED_OP` 且带 op 列表；digest 格式错/不匹配；
缺架构/架构不兼容；缺 buildId/driver；空观测图，全部按稳定错误码拒绝。

## 3. 边界（未完成）

- 尚未在 `NativeProviderSession`/ORT session 创建处调用该判定并保存本地 runner cache 身份（T40d 接线）；
- 未做真实节点上的库装载、cudaArch 探测、driver 版本与缺库/digest 拒绝实验（需实际 CUDA allocation）；
- 覆盖率映射表仍需按官方 1017 导出图的真实 op 清单建立。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 141、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 43、carried-state 61、kernel-abi 82、engram 45、quant 228、moe 52）。
