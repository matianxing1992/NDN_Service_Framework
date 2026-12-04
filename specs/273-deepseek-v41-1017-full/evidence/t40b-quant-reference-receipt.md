# Spec 273 · T40b 第一切片回执：FP8/FP4/UE8M0 独立 CPU 参考

> 分支 `spec273`。实现 C15 内核数值验证所需的**独立 CPU 参考**：E4M3 FN / E2M1 解码、
> UE8M0 block scale 解码、FP4 打包 tile 解码与 32 元素分块 FP8 GEMM 参考。
> 尚未实现 CUDA 内核或 GPU 数值证据（T40b/T40c 后续，工具链待 D4）。

## 1. 改动

| 文件 | 变更 |
| --- | --- |
| `cpp/adapters/deepseek/deepseek-v41-quant.hpp/.cpp`（新增） | `decodeFP8E4M3`（含 subnormal/NaN）、`decodeFP4E2M1`（低 nibble 在前）、`decodeUE8M0`（exponent bias 127、0 保留拒绝）、`DeepSeekV41FP4Packed` + `decodeFP4Tile`、`DeepSeekV41QuantizedGemm` + `referenceQuantizedGemm`（逐 32 元素 K 块、A/B 各自 UE8M0 block scale） |
| `tests/unit-tests/spec273-quant-reference.t.cpp`（新增） | 5 用例/39 断言 |
| `tests/wscript`、`tests/check-profiles.json` | 新 target `spec273-quant-reference` 与 source component 登记 |

## 2. 实测

| 命令 | 结果 |
| --- | --- |
| `waf build --targets=ndnsf-distributed-inference,spec273-quant-reference` | exit 0 |
| `./build/spec273-quant-reference` | **5/5 cases、39/39 assertions PASS** |

覆盖：E4M3 0/1.0/2.0/-1.0/0.9375/subnormal/NaN；E2M1 全表与负值、非法高 nibble；
UE8M0 127/128/126 与 0 拒绝；FP4 tile 全范围与子范围（行主序、低 nibble 先）；
M=1,N=2,K=64 分块 GEMM 精确值 64/128 与 A scale 只作用于所属 32 元素块的 96/192；
K 非 32 倍数、scale 数量不符、UE8M0=0 均拒绝。

## 3. 边界（未完成）

- 未实现 CUDA/ORT custom-op 内核与 GPU 数值证据（T40b 验收）；参考实现仅用于交叉验证；
- 未覆盖 FP4 GEMM（E2M1×UE8M0）、MoE/Sinkhorn/SWA 与动态激活量化参考（T40c）；
- 未与官方权重块/逐 op 参考数据对账（需真实模型与独立 oracle，T42）。

## 4. 回归（实跑）

`spec272-deepseek-catalog` 211/211、execution 1769/1769、stored-model 3629/3629、whole-region 2447/2447、
split 16/155；spec273 全部目标通过（multi-publication 141、parallel-facts 45、resource 32、parallel-catalog 25、
publication-transport 16、tp-slices 246、host-module 43、carried-state 59、kernel-abi 69、engram 44、quant 39）。

## 5. 第二切片：FP4 GEMM 与动态激活 scale 参考（2026-11-30）

**新增**（`deepseek-v41-quant.*`）：`DeepSeekV41FP4Gemm` + `referenceFP4Gemm`（A/B 均为 packed E2M1、
每 32 元素 K 块 UE8M0 block scale，逐值精确 float32 求和）；`nativeUE8M0ScaleForMaxAbs`：按 E4M3 FN 最大
448 选择 UE8M0 指数，使 `448×scale ≥ maxAbs` 且更小一档不覆盖。

**实测**：`spec273-quant-reference` **7/7 cases、60/60 assertions PASS**——FP4 GEMM M=1/N=2/K=64
精确 64/128、A scale 只作用于所属块 → 96/192；K 非 32 倍数、B 列数为奇、scale 数量不符拒绝；
动态 scale 对 1/448/1000/0.001 均满足覆盖且更小一档不覆盖，448→127、1→119，0/负/inf 拒绝。

**仍缺**：CUDA/ORT custom-op 内核与 GPU 逐 op 数值（T40b 验收）；MoE/Sinkhorn/SWA 参考（T40c）；
真实权重块对账（T42）。

## 6. 第三切片：动态激活量化参考（2026-11-30）

**新增**（`deepseek-v41-quant.*`）：`DeepSeekV41QuantizedActivation` + `quantizeActivationFP8` /
`dequantizeActivationFP8`：按每行每 32 元素块选 UE8M0 scale（覆盖块内 maxAbs、E4M3 范围 448），
逐元素 clamp 后取最近 E4M3 FN 值（参考用 255 有限码扫描，绝不产生 NaN 码），解码按块 scale 还原。

**实测**：`spec273-quant-reference` **8/8 cases、166/166 assertions PASS**——块 0 全 1.0 与块 1 全 1000
各自选 scale 且互不影响（小值块精确还原、大值块相对误差 ≤1/16）；全零块有合法 scale 且精确还原；
列非 32 倍数/长度不符/NaN 输入拒绝；scale 数量不符解码拒绝。

**仍缺**：CUDA/ORT custom-op 与 GPU 逐 op 数值（T40b 验收）；MoE/Sinkhorn/SWA 内核（T40c 参考已起步）；
真实权重/激活块对账（T42）。

## 7. 审计修正（AUD-5b916e58，2026-11-30）

- **B scale 语义修正为 C15 的 32×32 权重共享块**：`referenceQuantizedGemm`/`referenceFP4Gemm` 现在要求
  `N` 为 32 的倍数，`bScales` 数量为 `(K/32)×(N/32)`，索引 `block*columnBlocks + n/32`；测试改为 N=32 宽，
  列 0/1 有值、其余为 0。
- **UE8M0 非有限码拒绝**：`0x00` 与 `0xFF`（2^128→inf）都抛错；新增 GEMM `bScales=0xFF` 与 `decodeUE8M0(0xFF)` 负例。
- **NaN 负例改为满 32 元素块**，现在确实命中 NaN 检查而非长度检查。
- 边界：仍未用官方权重字节/真实 block scale 轴对账（需 T42 真实导出），CUDA 内核未实现。

## 8. 审计补充：FP8 共享尺度区分用例（2026-11-30）

新增断言（`spec273-quant-reference` **8/8、233 断言**）：
- FP8 传入逐列 scale 表（`blocks*N`）被拒绝，只有 `blocks*(N/32)` 的 32×32 tile 表合法；
- 同一 tile scale 同时作用于该 tile 的所有列（col0=128、col1=256 的已知答案）；
- 与既有 FP4 逐列尺度区分用例一起，固定 C15 “FP8 32×32 / FP4 1×32” 两种语义。
