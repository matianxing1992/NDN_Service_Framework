# Spec 273 · C12.4/T22 expert-parallel partial-sum GPU 验证（2026-11-30）

## 1. 运行结果

| Slurm job | 比较语义 | 结果 |
| --- | --- | --- |
| 314059 | GPU 对 BF16 rank partial 归约，与全专家 FP32 累加后转 BF16 的输出比较 | 140/256 失配，exit 1。探针 SHA256 `6acf881a4abc0ca964a899c689b98f3f56101cc39d9e6ae6fd5a75b42d4c9213`。工具记录 `16223`。 |
| 314060 | 分别比较 BF16 归约和 FP32 专家分解 | `reduction_mismatches=0 decomposition_mismatches=0`，各 256 元素。工具记录 `16230`。 |

4 个专家按连续区间分给 2 个 rank（rank0 为 0–1，rank1 为 2–3），每个 rank 用产品 FP8 GEMM kernel
计算自己专家的 up-projection 部分输出。第二次运行的比较范围如下。

- **reduction**：GPU 对 BF16 partial 归约，与 host 对同一组已舍入的 partial 求和后舍入一致。
- **decomposition**：FP32 rank partial 之和与单卡全部 4 个专家的 FP32 输出一致。

第二次运行验证了两个分项。首次整体对照保留为失败证据，该比较语义下没有新的通过结果。

## 2. 环境与工件

| 项 | 值 |
| --- | --- |
| GPU | itiger08 `NVIDIA RTX 5000 Ada Generation`，UUID `GPU-b76fa0fa-afae-8df6-a44c-158ccf9aa38b`，driver 560.28.03 |
| 构建 | `nvidia/cuda:12.4.1-devel-ubuntu20.04`，`nvcc -arch=sm_89` |
| 产品 kernel | `deepseek-v41-cuda-kernels.cu` sha256 `1c77d45b1a67fa1cb8d501f75793810af54ebc6273acf63c8325dcc60642f2f9` |
| 第二次运行的 probe | `Experiments/probes/spec273-cuda/moe_partial_sum_probe.cu`，二进制 sha256 `c4e14701b072c0ff7898751f996a3d9ab01bf3789e8dc39141857f4674443343` |

## 3. 边界

- 本探针使用合成张量（tokens=8、hidden=64、ffn=32），覆盖 4 个专家的 up-projection 分解及 BF16 partial 归约。
- router/top-k/shared-expert 单次计入由 `spec273-deepseek-moe-plan` 组件测试覆盖。真实 1017 量化权重、路由、worker/plan 路径及性能仍待验证。
