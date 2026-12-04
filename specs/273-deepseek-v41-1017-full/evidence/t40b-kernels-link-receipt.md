# Spec 273 · T40b 产品 CUDA kernel C ABI 链接与数值（2026-11-30）

## 1. 工件

| 项 | 值 |
| --- | --- |
| 产品源 | `NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/deepseek-v41-cuda-kernels.cu` |
| 导出 ABI | `ndnsf_deepseek_engram_gather_cuda`、`ndnsf_deepseek_fp8_gemm_cuda`、`ndnsf_deepseek_fp4_gemm_cuda`（stream-aware C ABI） |
| 探针 | `Experiments/probes/spec273-cuda/kernels_link_probe.cu`（与产品源一起编译） |
| 编译 | SIF 内 `nvcc -arch=sm_89 -O2 kernels_link_probe.cu deepseek-v41-cuda-kernels.cu` |
| 二进制 | sha256 `5fca36e7e44e494a370b9b1d25f90a8d5a2ad3437750c0922756aaca6677818a` |
| SIF | `cuda-devel-12.4.1.sif` sha256 `fe642231…6f1755`，nvcc 12.4.131 |

## 2. 运行结果

`srun -p bigTiger --gres=gpu:1 -N1 -n1 --time=00:03:00` → **itiger10**：
`NVIDIA RTX 5000 Ada Generation`，UUID `GPU-e08b1e6c-7181-d08b-6089-b4135e7b6a24`，driver 560.28.03，sm_89。

```
KERNELS_LINK_PROBE gather_mismatch=0 fp8_mismatch=0 fp4_mismatch=0
```

- EngramGather：32 token × 24 行 × 256 bf16，与 host E4M3/UE8M0 参考 0 失配；
- FP8 GEMM（32×32 共享权重量化尺度）：M4/N64/K64 随机张量 0 失配；
- FP4 GEMM（1×32 每列权重量化尺度）：同形状 0 失配。

## 3. 边界

- 产品源尚未接入 Waf 的 CUDA 构建目标（本分支默认构建无 CUDA 选项），也尚未包装为 ORT custom op；
- 未使用真实 DeepSeek 1017 权重/scale packing、未使用 203GB Engram 表；
- 未测性能；本证据只证明产品 kernel 源码可编译、C ABI 可链接、数值与参考一致。
- ORT custom-op 集成本轮尝试受本地 protobuf/ONNX 静态初始化崩溃与 /project 配额限制，未完成；
  SIF 与二进制保留于 `/project/tma1/ndnsf-di/cuda/`（配额已接近上限，后续需清理旧缓存/运行目录）。
