// Spec 273 C15 FP8/FP4 GEMM ORT CUDA custom ops (domain `ndnsf.deepseek`).
//
// These operators are thin ABI wrappers around the product CUDA kernels in
// adapters/deepseek/cuda/deepseek-v41-cuda-kernels.cu: no quantization math is
// implemented here. Build with nvcc against the installed ORT headers and the
// product kernel source, then load the library with RegisterCustomOpsLibrary.
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <cuda_runtime.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
cudaError_t ndnsf_deepseek_fp8_gemm_cuda(const unsigned char*, const unsigned char*,
                                         const unsigned char*, const unsigned char*, float*,
                                         std::uint64_t, std::uint64_t, std::uint64_t,
                                         cudaStream_t);
cudaError_t ndnsf_deepseek_fp4_gemm_cuda(const unsigned char*, const unsigned char*,
                                         const unsigned char*, const unsigned char*, float*,
                                         std::uint64_t, std::uint64_t, std::uint64_t,
                                         cudaStream_t);
}

namespace {

void
requireShape(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(std::string("deepseek quant op: ") + message);
}

struct Fp8GemmKernel
{
  Fp8GemmKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto a = ctx.GetInput(0);
    const auto b = ctx.GetInput(1);
    const auto aScales = ctx.GetInput(2);
    const auto bScales = ctx.GetInput(3);
    const auto aShape = a.GetTensorTypeAndShapeInfo().GetShape();
    const auto bShape = b.GetTensorTypeAndShapeInfo().GetShape();
    const auto aScaleShape = aScales.GetTensorTypeAndShapeInfo().GetShape();
    const auto bScaleShape = bScales.GetTensorTypeAndShapeInfo().GetShape();
    requireShape(aShape.size() == 2 && bShape.size() == 2 &&
                 aScaleShape.size() == 2 && bScaleShape.size() == 2,
                  "FP8 GEMM expects 2-D A, B and scale tensors");
    const std::uint64_t m = static_cast<std::uint64_t>(aShape[0]);
    const std::uint64_t k = static_cast<std::uint64_t>(aShape[1]);
    requireShape(static_cast<std::uint64_t>(bShape[0]) == k, "A/B K mismatch");
    const std::uint64_t n = static_cast<std::uint64_t>(bShape[1]);
    requireShape(k % 32 == 0 && n % 32 == 0, "FP8 GEMM K/N must be multiples of 32");
    requireShape(static_cast<std::uint64_t>(aScaleShape[0]) == m &&
                 static_cast<std::uint64_t>(aScaleShape[1]) == k / 32 &&
                 static_cast<std::uint64_t>(bScaleShape[0]) == k / 32 &&
                 static_cast<std::uint64_t>(bScaleShape[1]) == n / 32,
                  "FP8 GEMM scale shapes do not match A/B blocks");
    std::vector<std::int64_t> outputShape{static_cast<std::int64_t>(m),
                                          static_cast<std::int64_t>(n)};
    auto output = ctx.GetOutput(0, outputShape);
    const auto status = ndnsf_deepseek_fp8_gemm_cuda(
      a.GetTensorData<std::uint8_t>(), b.GetTensorData<std::uint8_t>(),
      aScales.GetTensorData<std::uint8_t>(), bScales.GetTensorData<std::uint8_t>(),
      output.GetTensorMutableData<float>(), m, n, k,
      static_cast<cudaStream_t>(ctx.GetGPUComputeStream()));
    if (status != cudaSuccess)
      throw std::runtime_error(std::string("FP8 GEMM launch failed: ") +
                               cudaGetErrorString(status));
  }
};

struct Fp4GemmKernel
{
  Fp4GemmKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto a = ctx.GetInput(0);
    const auto b = ctx.GetInput(1);
    const auto aScales = ctx.GetInput(2);
    const auto bScales = ctx.GetInput(3);
    const auto aShape = a.GetTensorTypeAndShapeInfo().GetShape();
    const auto bShape = b.GetTensorTypeAndShapeInfo().GetShape();
    const auto aScaleShape = aScales.GetTensorTypeAndShapeInfo().GetShape();
    const auto bScaleShape = bScales.GetTensorTypeAndShapeInfo().GetShape();
    requireShape(aShape.size() == 2 && bShape.size() == 2 &&
                 aScaleShape.size() == 2 && bScaleShape.size() == 2,
                  "FP4 GEMM expects 2-D packed A/B and scale tensors");
    const std::uint64_t m = static_cast<std::uint64_t>(aShape[0]);
    const std::uint64_t k = static_cast<std::uint64_t>(aShape[1]) * 2;
    const std::uint64_t n = static_cast<std::uint64_t>(bScaleShape[1]);
    requireShape(static_cast<std::uint64_t>(bShape[0]) == k &&
                 static_cast<std::uint64_t>(bShape[1]) * 2 == n,
                  "FP4 B shape does not match packed K/N");
    requireShape(static_cast<std::uint64_t>(bScaleShape[0]) == k / 32,
                  "FP4 bScales K-block count mismatch");
    requireShape(static_cast<std::uint64_t>(aScaleShape[0]) == m &&
                 static_cast<std::uint64_t>(aScaleShape[1]) == k / 32,
                  "FP4 aScales shape mismatch");
    requireShape(k % 32 == 0 && n % 2 == 0, "FP4 GEMM K/N shape is invalid");
    std::vector<std::int64_t> outputShape{static_cast<std::int64_t>(m),
                                          static_cast<std::int64_t>(n)};
    auto output = ctx.GetOutput(0, outputShape);
    const auto status = ndnsf_deepseek_fp4_gemm_cuda(
      a.GetTensorData<std::uint8_t>(), b.GetTensorData<std::uint8_t>(),
      aScales.GetTensorData<std::uint8_t>(), bScales.GetTensorData<std::uint8_t>(),
      output.GetTensorMutableData<float>(), m, n, k,
      static_cast<cudaStream_t>(ctx.GetGPUComputeStream()));
    if (status != cudaSuccess)
      throw std::runtime_error(std::string("FP4 GEMM launch failed: ") +
                               cudaGetErrorString(status));
  }
};

struct Fp8GemmOp : Ort::CustomOpBase<Fp8GemmOp, Fp8GemmKernel>
{
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new Fp8GemmKernel(api, info);
  }
  const char* GetName() const { return "FP8Gemm"; }
  const char* GetExecutionProviderType() const { return "CUDAExecutionProvider"; }
  size_t GetInputTypeCount() const { return 4; }
  ONNXTensorElementDataType GetInputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
};

struct Fp4GemmOp : Ort::CustomOpBase<Fp4GemmOp, Fp4GemmKernel>
{
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new Fp4GemmKernel(api, info);
  }
  const char* GetName() const { return "FP4Gemm"; }
  const char* GetExecutionProviderType() const { return "CUDAExecutionProvider"; }
  size_t GetInputTypeCount() const { return 4; }
  ONNXTensorElementDataType GetInputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
  }
};

} // namespace

#ifdef NDNSF_DEEPSEEK_COMBINED_CUDA_OPS
namespace ndnsf::di::deepseek {
void addCudaEngramGather(Ort::CustomOpDomain& domain);
} // namespace ndnsf::di::deepseek
#endif

extern "C" OrtStatus* ORT_API_CALL
RegisterCustomOps(OrtSessionOptions* options, const OrtApiBase* api)
{
  const auto* ortApi = api->GetApi(ORT_API_VERSION);
  try {
    static const auto domain = [ortApi] {
      Ort::InitApi(ortApi);
      static Fp8GemmOp fp8;
      static Fp4GemmOp fp4;
      Ort::CustomOpDomain result("ndnsf.deepseek");
      result.Add(&fp8);
      result.Add(&fp4);
#ifdef NDNSF_DEEPSEEK_COMBINED_CUDA_OPS
      ndnsf::di::deepseek::addCudaEngramGather(result);
#endif
      return result;
    }();
    return ortApi->AddCustomOpDomain(options, domain);
  }
  catch (const std::exception& error) {
    return ortApi->CreateStatus(ORT_FAIL, error.what());
  }
}
