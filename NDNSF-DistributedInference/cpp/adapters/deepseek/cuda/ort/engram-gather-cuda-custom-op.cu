// Spec 273 C13 EngramGather ORT CUDA custom op (domain `ndnsf.deepseek`).
//
// Thin ABI wrapper around the product CUDA kernel
// ndnsf_deepseek_engram_gather_cuda; no gather/quantization math lives here.
// Build with nvcc together with adapters/deepseek/cuda/deepseek-v41-cuda-kernels.cu.
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <cuda_runtime.h>

#include <algorithm>
#include <cstdint>
#include <limits>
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
    const auto indicesInfo = indices.GetTensorTypeAndShapeInfo();
    const auto tableInfo = table.GetTensorTypeAndShapeInfo();
    const auto indicesShape = indicesInfo.GetShape();
    if (indicesShape.size() < 2 || indicesShape.back() != 24 ||
        std::any_of(indicesShape.begin(), indicesShape.end(),
                    [] (auto extent) { return extent <= 0; }))
      throw std::runtime_error("EngramGather expects indices [...,24]");
    if (tableInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8)
      throw std::runtime_error("EngramGather expects a uint8 encoded table");
    const auto indexCount = indicesInfo.GetElementCount();
    if (indexCount == 0 || indexCount % 24 != 0 ||
        indexCount > std::numeric_limits<std::size_t>::max() / (256 * sizeof(Ort::BFloat16_t)))
      throw std::runtime_error("EngramGather output extent is invalid");
    const auto tableBytes = tableInfo.GetElementCount();
    if (tableBytes == 0 || tableBytes % 264 != 0)
      throw std::runtime_error("EngramGather table is not a multiple of 264 bytes");
    const auto rows = tableBytes / 264;
    std::vector<std::int64_t> hostIndices(indexCount);
    const auto* indicesData = indices.GetTensorData<std::int64_t>();
    auto* stream = static_cast<cudaStream_t>(ctx.GetGPUComputeStream());
    auto status = cudaMemcpyAsync(hostIndices.data(), indicesData,
                                  hostIndices.size() * sizeof(std::int64_t),
                                  cudaMemcpyDeviceToHost, stream);
    if (status == cudaSuccess) status = cudaStreamSynchronize(stream);
    if (status != cudaSuccess)
      throw std::runtime_error(std::string("EngramGather index copy failed: ") +
                               cudaGetErrorString(status));
    for (const auto row : hostIndices) {
      if (row < 0 || static_cast<std::uint64_t>(row) >= rows)
        throw std::runtime_error("EngramGather row is outside the encoded table");
    }
    std::vector<std::int64_t> outputShape(indicesShape.begin(), indicesShape.end());
    outputShape.push_back(256);
    auto output = ctx.GetOutput(0, outputShape);
    const auto* tableData = table.GetTensorData<std::uint8_t>();
    auto* outputData = output.GetTensorMutableData<Ort::BFloat16_t>();
    status = ndnsf_deepseek_engram_gather_cuda(
      indicesData, tableData, outputData, indexCount / 24, stream);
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

namespace ndnsf::di::deepseek {

void
addCudaEngramGather(Ort::CustomOpDomain& domain)
{
  static EngramGatherCudaOp cudaOp;
  domain.Add(&cudaOp);
}

} // namespace ndnsf::di::deepseek

#ifndef NDNSF_DEEPSEEK_COMBINED_CUDA_OPS
extern "C" OrtStatus* ORT_API_CALL
RegisterCustomOps(OrtSessionOptions* options, const OrtApiBase* api)
{
  const auto* ortApi = api->GetApi(ORT_API_VERSION);
  try {
    static const auto domain = [ortApi] {
      Ort::InitApi(ortApi);
      Ort::CustomOpDomain result("ndnsf.deepseek");
      ndnsf::di::deepseek::addCudaEngramGather(result);
      return result;
    }();
    return ortApi->AddCustomOpDomain(options, domain);
  }
  catch (const std::exception& error) {
    return ortApi->CreateStatus(ORT_FAIL, error.what());
  }
}
#endif
