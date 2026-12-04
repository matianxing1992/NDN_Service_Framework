# Spec 273 · T40b C13 EngramGather 作为 ORT CUDA custom op 首次通过（2026-11-30）

## 1. 结果

```
available providers: TensorrtExecutionProvider CUDAExecutionProvider CPUExecutionProvider
ORT_CUDA_CUSTOM_OP_PROBE elements=24576 mismatches=0 outputs=1
```

`ndnsf.deepseek::EngramGather` 作为 **CUDAExecutionProvider** custom op 在 GPU 上加载并执行：
输入 indices int64[4,24]、table uint8[2112]；输出 bf16[4,24,256]=24,576 值，与 host E4M3/UE8M0
参考 **0 失配**。custom op 内核直接在 ORT 的 CUDA compute stream 上启动（`GetGPUComputeStream`），
使用 device 指针。

## 2. 运行环境与工件

| 项 | 值 |
| --- | --- |
| 节点/GPU | itiger08，`NVIDIA RTX 5000 Ada Generation`，UUID `GPU-1feb7bb6-3081-3792-eab1-b37863b1b06a`，driver 560.28.03，32,760 MiB |
| 运行 SIF | candidate-spec272-56c85533-seal34b3ec22.sif，sha256 `cee4df3d40b9bae945bb3a04b5911f034d932db39ef1694a1a29c675d7b6e305`（ORT 1.31.1） |
| 构建 SIF | `nvidia/cuda:12.4.1-devel-ubuntu20.04`（glibc 2.31，与 candidate SIF 兼容；原 12.4-devel-ubuntu22 构建的 .so 需要 GLIBC_2.34 无法装载） |
| custom op 源 | `Experiments/probes/spec273-ort/engram_gather_cuda_op.cu` |
| libengram_gather_cuda_op.so | sha256 `11a829feb2040cbfb568d6f9beb3f0f0aceeed6ee99915813ecaecbf89930b8a` |
| probe 源/二进制 | `ort_custom_op_cuda_probe.cc` / sha256 `948a58f900eb461f2dada84ad77fe07770ed19051d96c45b16b9e4b474badd08` |
| 模型 | engram_gather.onnx sha256 `b87e11d6fc8a26e27b6b438b0e3c096d4e835130c627281ceea1f02925482da3` |

## 3. 环境处理

- GPU 节点容器需逐个绑定 host driver 库到 `/usr/lib/x86_64-linux-gnu` 并设置
  `LD_LIBRARY_PATH=/opt/onnxruntime/lib:/usr/lib/x86_64-linux-gnu`；
- custom op 必须用 **glibc ≤2.31** 的 CUDA devel 镜像构建，否则 candidate SIF 无法装载
  （`GLIBC_2.34 not found`）；
- ORT 的 pthread affinity 警告是 Slurm CPU mask 造成，非致命。

## 4. 边界

- 只验证 EngramGather；FP8/FP4 GEMM 的 CUDA custom op 仍是独立 kernel 探针（0 失配）；
- 未接入 NDNSF runner 的自动 kernel_abi→domain→库路径注入（helper 已实现）；
- 未使用真实 1017 权重/203GB 表；未测性能；
- 构建镜像保留在 `nvidia/cuda:12.4.1-devel-ubuntu20.04`（`/scratch` 临时，已清理）；产物 .so 保留在
  `/project/tma1/ndnsf-di/cuda/`。
