# Spec 273 · 产品 CUDA kernel 组件计时（2026-11-30）

## 1. 结果

srun（bigTiger 1×GPU）→ itiger08 `RTX 5000 Ada`，UUID `GPU-b76fa0fa-afae-8df6-a44c-158ccf9aa38b`，
driver 560.28.03，采样时 clocks.sm=210 MHz / clocks.mem=405 MHz（空闲降频，见边界）：

```
KERNEL_BENCH engram_gather_ms=0.034043 fp8_gemm_ms=0.018279 bf16_reduce_ms=0.001971
```

| kernel | 形状 | 迭代 | 平均延迟 |
| --- | --- | --- | --- |
| EngramGather（C13） | 32 tokens × 24 行（8 行合成表） | 200 | 34.0 µs |
| FP8 GEMM（C15） | M=4, N=64, K=64 | 200 | 18.3 µs |
| BF16 rank reduction | 4 ranks × 6144 bf16 | 200 | 2.0 µs |

## 2. 工件

- 产品 kernel `deepseek-v41-cuda-kernels.cu` sha256 `1c77d45b…`；
- bench 源 `Experiments/probes/spec273-cuda/kernels_bench.cu`，二进制 sha256 `a8d94c9b…`；
- 构建：`nvidia/cuda:12.4.1-devel-ubuntu20.04`，`nvcc -arch=sm_89`；
- 运行 SIF：candidate-spec272-56c85533-seal34b3ec22.sif。

## 3. 边界

- 空闲降频时钟下测量，**不是峰值性能**，也不是模型级吞吐；仅用于组件级相对/存在性记录；
- 合成张量，非 DeepSeek 1017 真实权重/203GB 表；小尺寸循环 200 次，未做 warmup 统计分布；
- 不作为 T41/T43 全量冷暖性能结论。

## 4. 追加：decode 形状 FP8/FP4 GEMM 计时（2026-11-30）

同一 bench 扩展为 M=4, N=2048, K=2048（decode 形状合成张量，100 次迭代）：

```
DEVICE NVIDIA RTX 6000 Ada Generation sm_89
KERNEL_BENCH engram_gather_ms=0.034284 fp8_gemm_ms=0.018739 bf16_reduce_ms=0.001924
fp8_decode_4x2048x2048_ms=0.555724 fp4_decode_4x2048x2048_ms=0.152319
fp8_decode_gflops=60.38 fp4_decode_gflops=220.29
```

- 主机 itiger06，driver 560.28.03，采样时 clocks.sm=210 MHz / mem=405 MHz（空闲降频）；
- 运行方式：SIF `candidate-spec272-56c85533-seal34b3ec22.sif`，bench 二进制经 stdin 送入计算节点
  `/tmp`（Tiger `/project` 用户配额已满，避免写入）；
- GFLOPS 为该合成形状下的**组件级**读数，**不是**官方权重或峰值性能，也不是 T41/T43 端到端吞吐；
- 与 CPU/参考实现分开记录；非有限值/覆盖/正确性仍以各自数值回执为准。

## 5. 工件

- bench 源 `Experiments/probes/spec273-cuda/kernels_bench.cu`；产品 kernel sha256 仍为 `1c77d45b…`；
- 二进制仅在 Tiger 上临时生成并运行，未新增 `/project` 大文件；临时 payload 已从 scratch 清理。
