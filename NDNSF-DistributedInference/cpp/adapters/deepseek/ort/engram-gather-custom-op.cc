// Spec 273 C13 EngramGather ORT custom op (domain `ndnsf.deepseek`).
//
// Product CPU kernel: the CUDA variant is built from adapters/deepseek/cuda with
// nvcc. The CPU kernel proves the ORT registration and the frozen ABI without a
// GPU; the runner requires a custom-op library whenever a plan names a custom
// domain (C15).
#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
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
    if (shape.size() < 2 || shape.back() != 24 ||
        std::any_of(shape.begin(), shape.end(), [] (auto extent) { return extent <= 0; }))
      throw std::runtime_error("EngramGather expects indices [...,24]");
    if (tableInfo.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8)
      throw std::runtime_error("EngramGather expects a uint8 encoded table");
    const auto count = indicesInfo.GetElementCount();
    if (count == 0 || count % 24 != 0 ||
        count > std::numeric_limits<std::size_t>::max() / (256 * sizeof(Ort::BFloat16_t)))
      throw std::runtime_error("EngramGather output extent is invalid");
    const auto* indicesData = indices.GetTensorData<std::int64_t>();
    const auto* tableData = table.GetTensorData<std::uint8_t>();
    const auto tableBytes = tableInfo.GetElementCount();
    if (tableBytes == 0 || tableBytes % 264 != 0)
      throw std::runtime_error("EngramGather table is not a multiple of 264 bytes");
    const auto tableRows = tableBytes / 264;
    std::vector<std::int64_t> outputShape(shape.begin(), shape.end());
    outputShape.push_back(256);
    auto output = ctx.GetOutput(0, outputShape);
    auto* outputData = output.GetTensorMutableData<Ort::BFloat16_t>();
    for (std::size_t row = 0; row < count; ++row) {
      const auto tableRow = indicesData[row];
      if (tableRow < 0 || static_cast<std::uint64_t>(tableRow) >= tableRows)
        throw std::runtime_error("EngramGather row is outside the encoded table");
      const auto* encoded = tableData + static_cast<std::size_t>(tableRow) * 264;
      auto* out = outputData + row * 256;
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

extern "C" OrtStatus* ORT_API_CALL
RegisterCustomOps(OrtSessionOptions* options, const OrtApiBase* api)
{
  const auto* ortApi = api->GetApi(ORT_API_VERSION);
  try {
    static const auto domain = [ortApi] {
      Ort::InitApi(ortApi);
      static EngramGatherOp cpuOp("CPUExecutionProvider");
      Ort::CustomOpDomain result("ndnsf.deepseek");
      result.Add(&cpuOp);
      return result;
    }();
    return ortApi->AddCustomOpDomain(options, domain);
  }
  catch (const std::exception& error) {
    return ortApi->CreateStatus(ORT_FAIL, error.what());
  }
}
