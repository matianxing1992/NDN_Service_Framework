# Spec 273 ORT custom-op probes (attempt)

`engram_gather_custom_op.cc` registers `ndnsf.deepseek::EngramGather` as an ORT
custom-op library (CPU kernel). `ort_custom_op_probe.cc` loads
`engram_gather.onnx`, registers the library and checks the output against the
host reference.

Status (2026-11-30): **passing on CPU**. Both build inside the candidate SIF
(g++9, ORT 1.31.1) and the probe reports
`ORT_CUSTOM_OP_PROBE elements=24576 mismatches=0`.

The first attempt segfaulted in session construction because
`RegisterCustomOps` wrapped the host `OrtSessionOptions*` in the owning C++
wrapper, which released the options on return. The fix is to call the C API
`Ort::GetApi().AddCustomOpDomain(options, domain)` directly. Evidence:
`specs/273-deepseek-v41-1017-full/evidence/t40b-ort-customop-receipt.md`.

This is experiment code, not product code: it is not loaded by NDNSF and does not
cover the CUDA execution provider.

Note: generating the ONNX model on the host requires linking
`build/libndnsf-distributed-inference.so` because standalone links against the
prebuilt `libonnx_proto.a` crash during protobuf static initialization.

## CUDA EP environment probe

`ort_cuda_probe.cc` creates an ORT session with CUDA EP and runs a 2x2 MatMul;
`gen_matmul.cc` generates the model (build with `-DONNX_ML=1
-DONNX_NAMESPACE=onnx` and link `build/libndnsf-distributed-inference.so` because
the standalone onnx_proto link crashes in protobuf static initialization).

On a Tiger GPU node the container needs the host driver libraries; binding them
one by one avoided the ld.so breakage of binding all of `/usr/lib64`:

```bash
BINDS="--bind /project"
for lib in /usr/lib64/libcuda.so.1 /usr/lib64/libnvidia-ml.so.1 \
           /usr/lib64/libnvidia-ptxjitcompiler.so.1 /usr/lib64/libnvidia-nvvm.so.4; do
  BINDS="$BINDS --bind $lib:/usr/lib/x86_64-linux-gnu/$(basename "$lib")"
done
apptainer exec --nv $BINDS "$SIF" bash -c \
  "LD_LIBRARY_PATH=/opt/onnxruntime/lib:/usr/lib/x86_64-linux-gnu ./ort-cuda-probe matmul.onnx"
```

Observed: `available providers: TensorrtExecutionProvider CUDAExecutionProvider
CPUExecutionProvider` and `MATMUL_RESULT 19.0 22.0 43.0 50.0`.

## CUDA custom op

The product library
`NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/ort/engram-gather-cuda-custom-op.cu`
registers `ndnsf.deepseek::EngramGather` for `CUDAExecutionProvider`; it wraps the
product CUDA kernel ABI and launches on ORT's CUDA compute stream. `ort_custom_op_cuda_probe.cc` loads it in a CUDA-EP
session and compares the output with the host reference.

Build with a **glibc 2.31** CUDA devel image (the ubuntu22.04 image produces a
library requiring `GLIBC_2.34`, which the candidate SIF cannot load):

```bash
apptainer exec nvidia-cuda-12.4.1-devel-ubuntu20.04.sif nvcc -std=c++17 \
  -arch=sm_89 -O2 -Xcompiler -fPIC -shared -I<ort-include> \
  -o libengram_gather_cuda_op.so \
  <repo>/NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/ort/engram-gather-cuda-custom-op.cu \
  <repo>/NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/deepseek-v41-cuda-kernels.cu
```

Run in the candidate SIF on a GPU node with the host driver libraries bound
individually (see the CUDA-EP section above). Observed on itiger08 (RTX 5000 Ada):
`ORT_CUDA_CUSTOM_OP_PROBE elements=24576 mismatches=0 outputs=1`.

## FP8/FP4 GEMM CUDA custom ops

The product library
`NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/ort/deepseek-quant-cuda-custom-ops.cu`
registers `ndnsf.deepseek::FP8Gemm` and `FP4Gemm` for `CUDAExecutionProvider`; `ort_quant_cuda_probe.cc` drives them with
`gen_matmul.cc fp8gemm|fp4gemm` models (M=4, N=64, K=64). Build the library with
the glibc 2.31 CUDA devel image exactly like the Engram op:

```bash
apptainer exec nvidia-cuda-12.4.1-devel-ubuntu20.04.sif nvcc -std=c++17 \
  -arch=sm_89 -O2 -Xcompiler -fPIC -shared -I<ort-include> \
  -o libdeepseek_quant_cuda_ops.so \
  <repo>/NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/ort/deepseek-quant-cuda-custom-ops.cu \
  <repo>/NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/deepseek-v41-cuda-kernels.cu
```

Observed on itiger08 (RTX 5000 Ada):
`ORT_FP8_GEMM_CUDA_PROBE elements=256 mismatches=0` and
`ORT_FP4_GEMM_CUDA_PROBE elements=256 mismatches=0`.
