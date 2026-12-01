// Spec 273 C13 EngramGather ORT CUDA custom op (domain `ndnsf.deepseek`).
//
// Thin ABI wrapper around the product CUDA kernel
// ndnsf_deepseek_engram_gather_cuda; no gather/quantization math lives here.
// Build with nvcc together with adapters/deepseek/cuda/deepseek-v41-cuda-kernels.cu.
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <cuda_runtime.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

extern "C" {
cudaError_t ndnsf_deepseek_engram_gather_cuda(const std::int64_t* indices,
                                              const unsigned char* encodedTable,
                                              void* output, std::uint64_t tokens,
                                              cudaStream_t stream);
}

namespace {

struct CudaEngramGatherKernel
{
  CudaEngramGatherKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto indices = ctx.GetInput(0);
    const auto table = ctx.GetInput(1);
    const auto indicesShape = indices.GetTensorTypeAndShapeInfo().GetShape();
    if (indicesShape.size() != 2 || indicesShape[1] != 24)
      throw std::runtime_error("EngramGather expects [tokens,24] int64 indices");
    const auto tokens = static_cast<std::int64_t>(indicesShape[0]);
    std::vector<std::int64_t> outputShape{tokens, 24, 256};
    auto output = ctx.GetOutput(0, outputShape);
    const auto* indicesData = indices.GetTensorData<std::int64_t>();
    const auto* tableData = table.GetTensorData<std::uint8_t>();
    auto* outputData = output.GetTensorMutableData<Ort::BFloat16_t>();
    const auto status = ndnsf_deepseek_engram_gather_cuda(
      indicesData, tableData, outputData, static_cast<std::uint64_t>(tokens),
      static_cast<cudaStream_t>(ctx.GetGPUComputeStream()));
    if (status != cudaSuccess)
      throw std::runtime_error(std::string("EngramGather CUDA launch failed: ") +
                               cudaGetErrorString(status));
  }
};

struct EngramGatherCudaOp : Ort::CustomOpBase<EngramGatherCudaOp, CudaEngramGatherKernel>
{
  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new CudaEngramGatherKernel(api, info);
  }
  const char* GetName() const { return "EngramGather"; }
  const char* GetExecutionProviderType() const { return "CUDAExecutionProvider"; }
  size_t GetInputTypeCount() const { return 2; }
  ONNXTensorElementDataType GetInputType(size_t index) const
  {
    return index == 0 ? ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64
                      : ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8;
  }
  size_t GetOutputTypeCount() const { return 1; }
  ONNXTensorElementDataType GetOutputType(size_t) const
  {
    return ONNX_TENSOR_ELEMENT_DATA_TYPE_BFLOAT16;
  }
};

} // namespace

extern "C" OrtStatus* ORT_API_CALL
RegisterCustomOps(OrtSessionOptions* options, const OrtApiBase* api)
{
  Ort::InitApi(api->GetApi(ORT_API_VERSION));
  static EngramGatherCudaOp cudaOp;
  static Ort::CustomOpDomain domain("ndnsf.deepseek");
  static bool added = false;
  if (!added) {
    domain.Add(&cudaOp);
    added = true;
  }
  Ort::ThrowOnError(Ort::GetApi().AddCustomOpDomain(options, domain));
  return nullptr;
}
