# Spec 273 · T40c FP8/FP4 GEMM 的 ORT CUDA custom op 通过（2026-11-30）

## 1. 结果

```
ORT_FP8_GEMM_CUDA_PROBE elements=256 mismatches=0
ORT_FP4_GEMM_CUDA_PROBE elements=256 mismatches=0
```

`ndnsf.deepseek::FP8Gemm` 与 `FP4Gemm` 作为 **CUDAExecutionProvider** custom op 在 GPU 上加载并执行，
M=4/N=64/K=64 随机量化张量输出与 host 参考逐值 0 失配（各 256 值）。

## 2. 环境与工件

| 项 | 值 |
| --- | --- |
| 节点/GPU | itiger08，`NVIDIA RTX 5000 Ada Generation`，UUID `GPU-1ce089b1-c288-2b3b-cc87-b4557a2291f5`，driver 560.28.03 |
| 运行 SIF | candidate-spec272-56c85533-seal34b3ec22.sif，sha256 `cee4df3d…`（ORT 1.31.1） |
| 构建 | `nvidia/cuda:12.4.1-devel-ubuntu20.04`（glibc 2.31），`nvcc -std=c++17 -arch=sm_89 -shared` |
| op 源 | `Experiments/probes/spec273-ort/deepseek_quant_cuda_ops.cu` |
| libdeepseek_quant_cuda_ops.so | sha256 `3696762524717897177b844740dfdfc1a74d184a97eb227c55a3d77fea12799f` |
| probe | `ort_quant_cuda_probe.cc` / sha256 `b51d341d180a84c7965111bbb2f52504348a38e51585ae6d165ddd1a5437b222` |
| 模型 | fp8gemm.onnx sha256 `35927ddf…`；fp4gemm.onnx sha256 `5fede74a…` |

## 3. 语义

- FP8：A/B E4M3，A scale 每 (row,K/32)，B scale 由 32×32 K/N tile 共享（`block*columnBlocks+n/32`）；
- FP4：A/B packed E2M1，B scale 为 1×32 每列（`block*n+column`）；
- 内核在 ORT CUDA compute stream 上启动，输入输出为 device 指针；输出 FP32 对照 host 参考。

## 4. 边界

- 合成分张量，不是真实 DeepSeek 1017 权重/scale packing；未测性能；
- 仅 CUDA EP；与 NDNSF runner 的自动 kernel_abi→domain→库注入尚未接（helper 已实现）；
- 产物保留于 `/project/tma1/ndnsf-di/cuda/`，构建用 u20 SIF 为 `/scratch` 临时件（已清理）。
