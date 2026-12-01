# DeepSeek CUDA custom-op libraries (ORT domain `ndnsf.deepseek`)

Product sources:

- `engram-gather-cuda-custom-op.cu`: C13 `EngramGather`.
- `deepseek-quant-cuda-custom-ops.cu`: C15 `FP8Gemm` and `FP4Gemm`.

Both are thin `Ort::CustomOpBase` wrappers that launch the product CUDA kernel
ABI in `../deepseek-v41-cuda-kernels.cu`; they contain no second copy of the
gather or quantized-GEMM math. Kernels run on ORT's CUDA compute stream with
`CUDAExecutionProvider` and consume device pointers.

The Waf tree does not configure nvcc, so these sources are built with the frozen
CUDA devel image (glibc 2.31) and installed next to the application; the runner
loads them through `RegisterCustomOpsLibrary` (see
`NativeModelRunnerSpec.customOpsLibraryPath`/`customOpsLibraryDigest`).

```bash
apptainer exec --bind <repo> --bind <ort-prefix> <cuda-devel-u20.sif> nvcc \
  -std=c++17 -arch=sm_89 -shared -Xcompiler -fPIC -I<ort-prefix>/include \
  -o libdeepseek-quant-cuda-ops.so \
  deepseek-quant-cuda-custom-ops.cu ../deepseek-v41-cuda-kernels.cu \
  -L<ort-prefix>/lib -lonnxruntime
```

Verified on itiger06 (RTX 6000 Ada, driver 560.28.03, candidate SIF
`candidate-spec272-56c85533-seal34b3ec22.sif`): FP8/FP4 256 elements each with
0 mismatches and EngramGather 24576 elements with 0 mismatches.
