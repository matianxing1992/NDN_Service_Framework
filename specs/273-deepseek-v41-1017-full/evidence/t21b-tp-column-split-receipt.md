# Spec 273 · T21b 两 rank 列并行 + SUM 的 GPU 数值等价（2026-11-30）

## 1. 结果

```
TP_COLUMN_SPLIT_PROBE ranks=2 m=4 n=64 k=64 elements=256 mismatches=0
```

- 单卡完整 FP8 GEMM（N=64）与“两个 rank 各持一半输出列（N=32）+ 各自 32×32 B-scale 列”
  运行同一产品 CUDA kernel 后按列拼接/求和的结果逐值一致（256 值，0 失配）；
- 验证 C12 dense column-parallel 的 shard 边界与 scale 轴在真实 GPU 上无错位。

## 2. 环境与工件

| 项 | 值 |
| --- | --- |
| GPU | itiger08 `NVIDIA RTX 5000 Ada Generation`，UUID `GPU-1ce089b1-c288-2b3b-cc87-b4557a2291f5`，driver 560.28.03 |
| 运行 SIF | candidate-spec272-56c85533-seal34b3ec22.sif（ORT 1.31.1） |
| 构建 | `nvidia/cuda:12.4.1-devel-ubuntu20.04`，`nvcc -arch=sm_89` |
| probe | `Experiments/probes/spec273-cuda/tp_column_split_probe.cu`，二进制 sha256 `9f9fee69e0aed68fb2e270c828023f20e6203d950921e0e267c3d023677eb5ce` |
| 产品 kernel | `deepseek-v41-cuda-kernels.cu` sha256 `0b8f25af66d7133bef9abb108dc8bf4b3e65c0699382663e9a06e02638514473` |

## 3. 边界

- 两个 rank 在同一进程/同一 GPU 上顺序执行，验证的是**数值与 shard/scale 语义**，不是跨节点传输/时序；
- 只覆盖 dense 列并行 FP8 GEMM；attention indexer 归约、MoE EP partial-sum、BF16 无 host 浮点归约未覆盖；
- 未用真实 DeepSeek 1017 权重；未测性能。

## 4. 追加：两 rank 行并行（K 切分）+ reduction（2026-11-30）

```
TP_ROW_PARALLEL_PROBE ranks=2 m=4 n=64 k=64 elements=256 mismatches=0
```

- 每个 rank 持 K 的一半（A 列、A scale 块、B 行、B scale 块），运行同一产品 FP8 GEMM kernel（K=32），
  由 egress rank 求和；结果与单卡 K=64 完整 GEMM 逐值一致；
- 覆盖 C12 row-parallel（o_proj/down_proj）的归约与 scale 块边界语义；
- probe：`Experiments/probes/spec273-cuda/tp_row_parallel_probe.cu`，二进制 sha256 `3e4746e1…`；
- 环境同前（itiger08 RTX5000 Ada，candidate SIF，u20 CUDA devel 构建）；
- 边界：同进程/同 GPU 顺序执行，非跨节点传输；未覆盖 BF16 归约与真实 1017 权重。

## 5. 追加：BF16 rank reduction（无 host 浮点回退）（2026-11-30）

产品 kernel 源新增 `ndnsf_deepseek_bf16_rank_sum_cuda`（最多 8 个 rank 的 bf16 partial 逐元素在 GPU 上求和
并输出 bf16）；probe 以 4 ranks × 6144 元素（24×256，对应 C13/C12 状态尺寸）对照 host 参考：

```
BF16_RANK_SUM_PROBE ranks=4 elements=6144 mismatches=0
```

- GPU：itiger08 RTX5000 Ada（UUID `GPU-b76fa0fa-…`，driver 560.28.03）；
- 产品 kernel sha256 `27ba6bf2…`；probe `bf16_reduce_probe.cu`，二进制 sha256 `fc349cb3…`；
- 覆盖审计指出的“宿主 SUM 只支持 FP32/FP16、不能承担 BF16 归约”缺口（数值层面）。
- 边界：同进程单 GPU；未接 worker 的 SUM 路径替换与真实 1017 权重。

## 6. 追加：indexer 归约 + top-k（C12 attention）（2026-11-30）

产品 kernel 新增 `ndnsf_deepseek_index_reduce_topk_cuda`：先对 rank 的 float 分数逐元素求和，
再按 token 选 top-k；相同分数按**较小候选索引优先**（与 host 参考一致）。

```
INDEX_REDUCE_TOPK_PROBE tokens=8 candidates=64 k=6 ranks=2 value_mismatches=0 index_mismatches=0
```

- GPU：itiger08 RTX5000 Ada（UUID `GPU-b76fa0fa-…`，driver 560.28.03）；
- 产品 kernel sha256 `1c77d45b…`；probe 二进制 sha256 `57f18c2b…`；
- 测试数据使用粗粒度等值分数显式覆盖 tie 规则；归约值与 top-k 索引均 0 失配。
- 边界：合成分数、非真实 DeepSeek indexer 权重/mask；未接 worker/plan 路径。
