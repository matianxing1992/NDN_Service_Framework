// Spec 273 C13 CUDA custom op for ORT domain `ndnsf.deepseek` (EngramGather).
//
// Built with the CUDA devel SIF (`nvcc`) against the candidate SIF's ORT 1.31
// headers, then loaded by the candidate SIF on a GPU node. The kernel consumes
// device pointers from the ORT CUDA EP and launches on the ORT compute stream.
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <cuda_bf16.h>
#include <cuda_runtime.h>

#include <cstdint>

namespace {

__device__ float
decodeE4M3(unsigned char value)
{
  const bool negative = (value & 0x80) != 0;
  const unsigned exponent = (value >> 3) & 0x0F;
  const unsigned mantissa = value & 0x07;
  if (exponent == 0)
    return (negative ? -1.0f : 1.0f) * ldexpf(static_cast<float>(mantissa), -9);
  if (exponent == 0x0F && mantissa == 0x07)
    return nanf("");
  return (negative ? -1.0f : 1.0f) *
    ldexpf(1.0f + static_cast<float>(mantissa) / 8.0f,
           static_cast<int>(exponent) - 7);
}

__device__ float
decodeUE8M0(unsigned char value)
{
  return ldexpf(1.0f, static_cast<int>(value) - 127);
}

__global__ void
engramGatherKernel(const std::int64_t* indices, const unsigned char* table,
                   __nv_bfloat16* output, std::int64_t tokens)
{
  const std::int64_t token = blockIdx.x;
  const std::int64_t row = threadIdx.x;
  if (token >= tokens || row >= 24)
    return;
  const std::int64_t tableRow = indices[token * 24 + row];
  const unsigned char* encoded = table + tableRow * 264;
  __nv_bfloat16* out = output + (token * 24 + row) * 256;
  for (std::int64_t block = 0; block < 8; ++block) {
    const float scale = decodeUE8M0(encoded[256 + block]);
    for (std::int64_t offset = 0; offset < 32; ++offset) {
      const auto value = static_cast<std::int64_t>(block * 32 + offset);
      out[value] = __float2bfloat16(decodeE4M3(encoded[value]) * scale);
    }
  }
}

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
    auto* stream = static_cast<cudaStream_t>(ctx.GetGPUComputeStream());
    engramGatherKernel<<<static_cast<unsigned>(tokens), 32, 0, stream>>>(
      indicesData, tableData, reinterpret_cast<__nv_bfloat16*>(outputData), tokens);
    const auto status = cudaGetLastError();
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
