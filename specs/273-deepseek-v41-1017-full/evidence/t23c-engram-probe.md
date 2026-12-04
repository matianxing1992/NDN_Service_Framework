# Spec 273 · T23c 探针记录（2026-11-30）

## Tiger 探针（只读）

- `ssh itiger` 登录可达；`squeue -u tma1` 显示用户既有作业（313986/313985 RUNNING、313639 PENDING 等），
  未提交新作业。
- `/project/tma1/ndnsf-di/sif/` 有多个 `candidate-spec272-*.sif`；抽查
  `candidate-spec272-76dac743-seal92a80508.sif`：容器内 **无 `nvcc`**，无法构建 C15 CUDA 内核。
- `/project` 900T、已用 78T；`/project/tma1/ndnsf-di` 约 156G（含历史 SIF）。

## 本机可做的 C13 证据

- 组件级 host-gather：合成 24 行×6336B 表，`gatherRows` 只读声明行并计数；
  见 `t23a-host-module-receipt.md` 追加节（7 用例/623 断言）。
- 本机无 CUDA 工具链/GPU，无法产出真实 203GB 表或 GPU gather 延迟/同步/共享内存测量。

结论：T23c 的真实计量仍被本机 CUDA 与 Tiger 模型资产阻塞；当前只有组件级行读取证据。

## 追加：GPU 节点与 CUDA 工具链探针（2026-11-30）

通过 Slurm（partition `bigTiger`，1×GPU，3 分钟）在 itiger02 上实测：
- GPU：`NVIDIA RTX 6000 Ada Generation`，UUID `GPU-254d5117-9a30-dfd1-5c38-51d196853e8b`；
- 节点 PATH 无 `nvcc`，`/usr/local/cuda*` 不存在，`ldconfig` 无 `libcudart/libcublas`；
- `wan271-cuda-.../application.sif`（4.1G）内亦无 `nvcc`（仅 runtime）。
- login 既有 `candidate-spec272-*` SIF 同样无 `nvcc`。

结论：当前 Tiger 环境没有可用的 CUDA toolkit，C15/T40 CUDA 内核无法构建；需要 CUDA devel SIF（尚未提供），
因此 T40/T21/T23c 的真实 GPU 证据仍被环境阻塞。已无新增作业残留（3 个 srun 探针均已结束）。
