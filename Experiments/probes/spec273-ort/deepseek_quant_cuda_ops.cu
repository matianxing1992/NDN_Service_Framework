// Spec 273 C15 FP8/FP4 GEMM CUDA custom ops for ORT domain `ndnsf.deepseek`.
//
// FP8: B weight scale is shared by the whole 32x32 K/N tile.
// FP4: B weight scale is 1x32 per output column and K block.
// Both kernels run on the ORT CUDA compute stream and consume device pointers.
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <cuda_runtime.h>

#include <cstdint>
#include <stdexcept>
#include <string>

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
decodeE2M1(unsigned char nibble)
{
  const float magnitudes[8] = {0.0f, 0.5f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f, 6.0f};
  const bool negative = (nibble & 0x08) != 0;
  const float magnitude = magnitudes[nibble & 0x07];
  return negative ? -magnitude : magnitude;
}

__device__ float
decodeUE8M0(unsigned char value)
{
  return ldexpf(1.0f, static_cast<int>(value) - 127);
}

__device__ unsigned char
nibbleAt(const unsigned char* bytes, std::uint64_t index)
{
  const auto byte = bytes[index / 2];
  return (index % 2 == 0) ? static_cast<unsigned char>(byte & 0x0F)
                          : static_cast<unsigned char>((byte >> 4) & 0x0F);
}

__global__ void
fp8GemmKernel(const unsigned char* a, const unsigned char* b,
              const unsigned char* aScales, const unsigned char* bScales,
              float* out, std::uint64_t m, std::uint64_t n, std::uint64_t k)
{
  const auto row = blockIdx.y;
  const auto column = blockIdx.x * blockDim.x + threadIdx.x;
  if (row >= m || column >= n)
    return;
  const std::uint64_t blocks = k / 32;
  const std::uint64_t columnBlocks = n / 32;
  float sum = 0.0f;
  for (std::uint64_t block = 0; block < blocks; ++block) {
    const float aScale = decodeUE8M0(aScales[row * blocks + block]);
    const float bScale = decodeUE8M0(bScales[block * columnBlocks + column / 32]);
    float blockSum = 0.0f;
    for (std::uint64_t offset = 0; offset < 32; ++offset) {
      const auto index = block * 32 + offset;
      blockSum += decodeE4M3(a[row * k + index]) * decodeE4M3(b[index * n + column]);
    }
    sum += blockSum * aScale * bScale;
  }
  out[row * n + column] = sum;
}

__global__ void
fp4GemmKernel(const unsigned char* a, const unsigned char* b,
              const unsigned char* aScales, const unsigned char* bScales,
              float* out, std::uint64_t m, std::uint64_t n, std::uint64_t k)
{
  const auto row = blockIdx.y;
  const auto column = blockIdx.x * blockDim.x + threadIdx.x;
  if (row >= m || column >= n)
    return;
  const std::uint64_t blocks = k / 32;
  float sum = 0.0f;
  for (std::uint64_t block = 0; block < blocks; ++block) {
    const float aScale = decodeUE8M0(aScales[row * blocks + block]);
    const float bScale = decodeUE8M0(bScales[block * n + column]);
    float blockSum = 0.0f;
    for (std::uint64_t offset = 0; offset < 32; ++offset) {
      const auto index = block * 32 + offset;
      blockSum += decodeE2M1(nibbleAt(a, row * k + index)) *
                  decodeE2M1(nibbleAt(b, index * n + column));
    }
    sum += blockSum * aScale * bScale;
  }
  out[row * n + column] = sum;
}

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
    requireShape(aShape.size() == 2 && bShape.size() == 2,
                  "FP8 GEMM expects 2-D A and B");
    const std::uint64_t m = static_cast<std::uint64_t>(aShape[0]);
    const std::uint64_t k = static_cast<std::uint64_t>(aShape[1]);
    requireShape(static_cast<std::uint64_t>(bShape[0]) == k, "A/B K mismatch");
    const std::uint64_t n = static_cast<std::uint64_t>(bShape[1]);
    requireShape(k % 32 == 0 && n % 32 == 0, "FP8 GEMM K/N must be multiples of 32");
    std::vector<std::int64_t> outputShape{static_cast<std::int64_t>(m),
                                          static_cast<std::int64_t>(n)};
    auto output = ctx.GetOutput(0, outputShape);
    auto* stream = static_cast<cudaStream_t>(ctx.GetGPUComputeStream());
    const auto grid = dim3(static_cast<unsigned>((n + 31) / 32),
                           static_cast<unsigned>(m));
    fp8GemmKernel<<<grid, 32, 0, stream>>>(
      a.GetTensorData<std::uint8_t>(), b.GetTensorData<std::uint8_t>(),
      aScales.GetTensorData<std::uint8_t>(), bScales.GetTensorData<std::uint8_t>(),
      output.GetTensorMutableData<float>(), m, n, k);
    const auto status = cudaGetLastError();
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
    const auto bScalaShape = bScales.GetTensorTypeAndShapeInfo().GetShape();
    requireShape(aShape.size() == 2 && bScalaShape.size() == 2,
                  "FP4 GEMM expects 2-D packed A and bScales");
    const std::uint64_t m = static_cast<std::uint64_t>(aShape[0]);
    const std::uint64_t k = static_cast<std::uint64_t>(aShape[1]) * 2;
    requireShape(static_cast<std::uint64_t>(bScalaShape[0]) == k / 32,
                  "FP4 bScales K-block count mismatch");
    const std::uint64_t n = static_cast<std::uint64_t>(bScalaShape[1]);
    requireShape(k % 32 == 0 && n % 2 == 0, "FP4 GEMM K/N shape is invalid");
    std::vector<std::int64_t> outputShape{static_cast<std::int64_t>(m),
                                          static_cast<std::int64_t>(n)};
    auto output = ctx.GetOutput(0, outputShape);
    auto* stream = static_cast<cudaStream_t>(ctx.GetGPUComputeStream());
    const auto grid = dim3(static_cast<unsigned>((n + 31) / 32),
                           static_cast<unsigned>(m));
    fp4GemmKernel<<<grid, 32, 0, stream>>>(
      a.GetTensorData<std::uint8_t>(), b.GetTensorData<std::uint8_t>(),
      aScales.GetTensorData<std::uint8_t>(), bScales.GetTensorData<std::uint8_t>(),
      output.GetTensorMutableData<float>(), m, n, k);
    const auto status = cudaGetLastError();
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

extern "C" OrtStatus* ORT_API_CALL
RegisterCustomOps(OrtSessionOptions* options, const OrtApiBase* api)
{
  Ort::InitApi(api->GetApi(ORT_API_VERSION));
  static Fp8GemmOp fp8;
  static Fp4GemmOp fp4;
  static Ort::CustomOpDomain domain("ndnsf.deepseek");
  static bool added = false;
  if (!added) {
    domain.Add(&fp8);
    domain.Add(&fp4);
    added = true;
  }
  Ort::ThrowOnError(Ort::GetApi().AddCustomOpDomain(options, domain));
  return nullptr;
}
