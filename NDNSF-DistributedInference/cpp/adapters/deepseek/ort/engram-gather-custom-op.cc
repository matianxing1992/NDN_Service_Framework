// Spec 273 C13 EngramGather ORT custom op (domain `ndnsf.deepseek`).
//
// Product CPU kernel: the CUDA variant is built from adapters/deepseek/cuda with
// nvcc. The CPU kernel proves the ORT registration and the frozen ABI without a
// GPU; the runner requires a custom-op library whenever a plan names a custom
// domain (C15).
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

float
decodeE4M3(unsigned char value)
{
  const bool negative = (value & 0x80) != 0;
  const unsigned exponent = (value >> 3) & 0x0F;
  const unsigned mantissa = value & 0x07;
  if (exponent == 0)
    return (negative ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mantissa), -9);
  if (exponent == 0x0F && mantissa == 0x07)
    return std::nanf("");
  return (negative ? -1.0f : 1.0f) *
    std::ldexp(1.0f + static_cast<float>(mantissa) / 8.0f,
               static_cast<int>(exponent) - 7);
}

float
decodeUE8M0(unsigned char value)
{
  return std::ldexp(1.0f, static_cast<int>(value) - 127);
}

struct EngramGatherKernel
{
  EngramGatherKernel(const OrtApi&, const OrtKernelInfo*) {}

  void Compute(OrtKernelContext* context) const
  {
    Ort::KernelContext ctx(context);
    const auto indices = ctx.GetInput(0);
    const auto table = ctx.GetInput(1);
    const auto indicesInfo = indices.GetTensorTypeAndShapeInfo();
    const auto tableInfo = table.GetTensorTypeAndShapeInfo();
    const auto shape = indicesInfo.GetShape();
    if (shape.size() < 2 || shape.back() != 24)
      throw std::runtime_error("EngramGather expects indices [...,24]");
    if (tableInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8)
      throw std::runtime_error("EngramGather expects a uint8 encoded table");
    std::size_t tokens = 1;
    for (std::size_t index = 0; index + 1 < shape.size(); ++index) {
      if (shape[index] <= 0)
        throw std::runtime_error("EngramGather token dimension is unknown");
      tokens *= static_cast<std::size_t>(shape[index]);
    }
    const auto* indicesData = indices.GetTensorData<std::int64_t>();
    const auto* tableData = table.GetTensorData<std::uint8_t>();
    const auto tableBytes = tableInfo.GetElementCount();
    std::vector<std::int64_t> outputShape(shape.begin(), shape.end());
    outputShape.push_back(256);
    auto output = ctx.GetOutput(0, outputShape);
    auto* outputData = output.GetTensorMutableData<Ort::BFloat16_t>();
    for (std::size_t token = 0; token < tokens; ++token) {
      for (std::size_t row = 0; row < 24; ++row) {
        const auto tableRow = indicesData[token * 24 + row];
        if (tableRow < 0 || static_cast<std::size_t>(tableRow) * 264 + 264 > tableBytes)
          throw std::runtime_error("EngramGather row is outside the encoded table");
        const auto* encoded = tableData + static_cast<std::size_t>(tableRow) * 264;
        auto* out = outputData + (token * 24 + row) * 256;
        for (std::size_t block = 0; block < 8; ++block) {
          const float scale = decodeUE8M0(encoded[256 + block]);
          for (std::size_t offset = 0; offset < 32; ++offset) {
            const auto value = block * 32 + offset;
            const float decoded = decodeE4M3(encoded[value]) * scale;
            Ort::BFloat16_t bf16;
            bf16.val = toBFloat16Bits(decoded);
            out[value] = bf16;
          }
        }
      }
    }
  }

  static std::uint16_t toBFloat16Bits(float value)
  {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const auto rounded = bits + 0x7FFF + ((bits >> 16) & 1);
    return static_cast<std::uint16_t>(rounded >> 16);
  }
};

struct EngramGatherOp : Ort::CustomOpBase<EngramGatherOp, EngramGatherKernel>
{
  explicit EngramGatherOp(const char* provider) : m_provider(provider) {}

  void* CreateKernel(const OrtApi& api, const OrtKernelInfo* info) const
  {
    return new EngramGatherKernel(api, info);
  }
  const char* GetName() const { return "EngramGather"; }
  const char* GetExecutionProviderType() const { return m_provider; }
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

private:
  const char* m_provider;
};

} // namespace

namespace {

Ort::CustomOpDomain&
customDomain()
{
  static EngramGatherOp cpuOp("CPUExecutionProvider");
  static Ort::CustomOpDomain domain("ndnsf.deepseek");
  static bool added = false;
  if (!added) {
    domain.Add(&cpuOp);
    added = true;
  }
  return domain;
}

} // namespace

extern "C" OrtStatus* ORT_API_CALL
RegisterCustomOps(OrtSessionOptions* options, const OrtApiBase* api)
{
  Ort::InitApi(api->GetApi(ORT_API_VERSION));
  // Use the C API directly: wrapping the host's OrtSessionOptions in the owning
  // C++ wrapper would release it when RegisterCustomOps returns and ORT would
  // later use freed memory.
  Ort::ThrowOnError(Ort::GetApi().AddCustomOpDomain(options, customDomain()));
  return nullptr;
}
