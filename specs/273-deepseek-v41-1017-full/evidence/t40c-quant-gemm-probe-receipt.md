# Spec 273 · T40c FP8/FP4 CUDA GEMM 数值探针（2026-11-30）

## 1. 工件身份

| 项 | 值 |
| --- | --- |
| CUDA devel SIF | `/project/tma1/ndnsf-di/cuda/cuda-devel-12.4.1.sif`，sha256 `fe642231395bcbe955c8181e458e4e2ae62b49c1380d14314f6725c2466f1755` |
| nvcc | CUDA 12.4.131（`cuda_12.4.r12.4/compiler.34097967_0`） |
| probe 源 | `Experiments/probes/spec273-cuda/quant_gemm_probe.cu` |
| probe 二进制 | sha256 `b2acdc7f548570fb02ab18d024cb84ffba10e50408d63c0838a318af0fcc0667` |
| 编译 | SIF 内 `nvcc -arch=sm_89 -O2` |

## 2. 运行环境与结果

`srun -p bigTiger --gres=gpu:1 -N1 -n1 --time=00:03:00` → **itiger10**：
- `NVIDIA RTX 5000 Ada Generation`，UUID `GPU-76e25836-c187-24b1-e2f7-3fd3d73b6956`，
  driver `560.28.03`，32,760 MiB；
- 输出：`QUANT_GEMM_PROBE m=4 n=64 k=64 fp8_mismatch=0 fp4_mismatch=0`。

## 3. 语义覆盖

- FP8 GEMM：A/B 为 E4M3、A scale 每 (row,K/32)、B scale 由 32×32 K/N tile 共享
  （索引 `block*columnBlocks + n/32`），输出 FP32 与 host 参考逐值容差对照（0 失配）。
- FP4 GEMM：A/B packed E2M1，B scale 为 1×32 每列（索引 `block*n+column`），
  同样逐值对照（0 失配）。
- 参考实现与 `deepseek-v41-quant` 的 host 参考一致（同一 decode/索引规则）。

## 4. 边界

- 实验探针，不是产品 ORT custom op；未注册为 ORT kernel、未进入 NDNSF Provider 执行链；
- 合成随机张量（M=4,N=64,K=64），不是 DeepSeek 1017 真实权重或真实 scale packing；
- 未做性能测量（本次只验证数值与可装载性）；SIF 保留供后续实验。
