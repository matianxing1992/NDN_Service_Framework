# Spec 273 · T40a candidate SIF 的 ORT CUDA EP 实测（2026-11-30）

## 1. 结果

candidate SIF 的 ORT 1.31 CUDA EP 在 Tiger GPU 节点上成功创建 session 并执行 MatMul：

```
available providers: TensorrtExecutionProvider CUDAExecutionProvider CPUExecutionProvider
MATMUL_RESULT 19.0 22.0 43.0 50.0     # [1,2;3,4] × [5,6;7,8]
```

- 节点 itiger08：`NVIDIA RTX 5000 Ada Generation`，UUID `GPU-1feb7bb6-3081-3792-eab1-b37863b1b06a`，
  driver 560.28.03，32,760 MiB；
- 结果与 CPU 参考一致（19/22/43/50）。

## 2. 工件

| 项 | 值 |
| --- | --- |
| SIF | `/project/tma1/ndnsf-di/sif/candidate-spec272-56c85533-seal34b3ec22.sif`，sha256 `cee4df3d40b9bae945bb3a04b5911f034d932db39ef1694a1a29c675d7b6e305` |
| 模型 | `matmul.onnx`（100B），sha256 `db998f5bbe6b4e7cb2231e2d9d92b661043b725ed3ef60cf5332642913168b51` |
| probe | `ort-cuda-probe`，sha256 `ae53e34b2b842b36f5a95dc9a56dbc260207f52a1ca81db2fac41114c0cde0c1` |
| probe 源 | `Experiments/probes/spec273-ort/ort_cuda_probe.cc`（模型生成 `gen_matmul.cc`） |

## 3. 关键环境处理

容器内没有 `libcuda.so.1`，且 `apptainer --nv` 未注入（容器无 `/.singularity.d/libs/libcuda`）。
在 GPU 节点上把 host 的驱动库**逐个**绑定到容器的 `/usr/lib/x86_64-linux-gnu` 并加入
`LD_LIBRARY_PATH` 后 CUDA EP 可用：

```
/usr/lib64/libcuda.so.1
/usr/lib64/libnvidia-ml.so.1
/usr/lib64/libnvidia-ptxjitcompiler.so.1
/usr/lib64/libnvidia-nvvm.so.4
```

不能整目录 bind `/usr/lib64`（会破坏容器 ld.so/glibc 初始化）。ORT 打印的
`pthread_setaffinity_np failed` 是 Slurm CPU mask 警告，非致命。

## 4. 边界

- 只验证标准 MatMul 的 CUDA EP 可用性；未验证 CUDA custom op（候选 SIF 无我们的 CUDA op 库，
  且 C15 的 CUDA kernel 需在 devel SIF 内构建）；
- 未做性能测量；未验证 TensorRT EP；
- 该 driver-lib 绑定方式是实验运行约定，不是安装候选的正式运行配置。
