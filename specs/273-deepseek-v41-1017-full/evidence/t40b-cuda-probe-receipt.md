# Spec 273 · T40 CUDA 工具链与 C13 kernel 数值探针（2026-11-30）

## 1. 工件身份

| 项 | 值 |
| --- | --- |
| CUDA devel SIF | `/project/tma1/ndnsf-di/cuda/cuda-devel-12.4.1.sif`，sha256 `fe642231395bcbe955c8181e458e4e2ae62b49c1380d14314f6725c2466f1755`（3.9G） |
| nvcc | CUDA 12.4, V12.4.131, `cuda_12.4.r12.4/compiler.34097967_0` |
| probe 源 | `Experiments/probes/spec273-cuda/engram_gather_probe.cu` |
| probe 二进制 | sha256 `cbf60317a42e1d28e3d27690abc942da16ce3e59fc71eb6222849b0a1e02e98c` |
| 编译 | `nvcc -arch=sm_89 -O2`（在 SIF 内） |

## 2. 运行环境与结果

Slurm `srun -p bigTiger --gres=gpu:1 -N1 -n1 --time=00:03:00` → **itiger11**：
- GPU `NVIDIA RTX 5000 Ada Generation`，UUID `GPU-7dbb01ba-9f3d-78c5-693f-9637c7a5e82e`，
  driver `560.28.03`，32,760 MiB；
- probe 输出：`DEVICE NVIDIA RTX 5000 Ada Generation sm_89`
  `ENGRAM_GATHER_PROBE tokens=32 values=196608 mismatches=0 rows=8`。

探针内容：8 行×264B 合成 E4M3+UE8M0 表，32 token × 24 行 gather，逐值 CPU 参考对照
（196,608 bf16 值，0 失配）。

## 3. 边界

- 这是**实验探针**，不是产品 custom op：未通过 ORT session 加载，未使用 203GB 真实 Engram 表，
  未覆盖 FP8/FP4 GEMM 内核；
- CUDA toolkit 只存在于该 devel SIF；Tiger 节点自身无 nvcc、候选 SIF 无 nvcc；
- 保留 SIF 供后续 CUDA kernel 实验；未产生新的 Slurm 常驻作业（3 个探针作业均结束）。

## 4. 复现命令

见 `Experiments/probes/spec273-cuda/README.md`。
