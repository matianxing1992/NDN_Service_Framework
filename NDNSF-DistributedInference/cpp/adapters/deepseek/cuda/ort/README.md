# DeepSeek CUDA custom-op libraries (ORT domain `ndnsf.deepseek`)

Product sources:

- `engram-gather-cuda-custom-op.cu`: C13 `EngramGather`.
- `deepseek-quant-cuda-custom-ops.cu` registers `FP8Gemm`, `FP4Gemm` and `FP8FP4Linear`.

Both are thin `Ort::CustomOpBase` wrappers that launch the product CUDA kernel
ABI in `../deepseek-v41-cuda-kernels.cu`; they contain no second copy of the
gather or quantized-GEMM math. Kernels run on ORT's CUDA compute stream with
`CUDAExecutionProvider` and consume device pointers.

The Waf tree does not configure nvcc. Build the combined library in the frozen
CUDA development image and include it in the same verified application release
as the Provider. Freezing the target architecture list belongs to that release.
The quantized DeepSeek Provider takes the absolute installed library path and
its `sha256:<hex>` from the image's
`NDNSF_DI_CUSTOM_OPS_LIBRARY` and `NDNSF_DI_CUSTOM_OPS_LIBRARY_SHA256`.
The runner checks the library before ORT registers it.

```bash
nvcc -std=c++17 -arch=sm_89 -DNDNSF_DEEPSEEK_COMBINED_CUDA_OPS \
  -shared -Xcompiler -fPIC -I"$ort_prefix/include" \
  -o libdeepseek-cuda-ops.so \
  deepseek-quant-cuda-custom-ops.cu engram-gather-cuda-custom-op.cu \
  ../deepseek-v41-cuda-kernels.cu -L"$ort_prefix/lib" -lonnxruntime
```

The two original component libraries were verified separately on itiger06
(RTX 6000 Ada, driver 560.28.03, candidate SIF
`candidate-spec272-56c85533-seal34b3ec22.sif`): FP8/FP4 256 elements each with
0 mismatches and EngramGather 24576 elements with 0 mismatches. The combined
source registers the original operators and `FP8FP4Linear`. The latter
implements the frozen 1017 expert linear layout with FP8 `[M,K]` activations,
FP4 `[N,K/2]` packed weights and BF16 `[M,N]` output. Both scale tensors use
UE8M0 per row and 32 K elements. Higher-rank activations must be flattened and
restored by the ONNX graph. The mixed operator needs its own numerical
qualification. A complete 1017 graph also needs the companion activation
quantization operator, the remaining kernel families and a verified release.
