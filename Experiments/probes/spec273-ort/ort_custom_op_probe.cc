// Spec 273 ORT custom-op probe: load `engram_gather.onnx`, register the
// `ndnsf.deepseek` custom-op library and execute EngramGather on CPU, comparing
// the bf16 output against a host reference.
//
// Build and run inside the candidate SIF's ORT environment (the devel SIF is only
// needed for the CUDA kernels; this probe is CPU).
#include <onnxruntime_cxx_api.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

float
hostE4M3(unsigned char value)
{
  const bool negative = (value & 0x80) != 0;
  const unsigned exponent = (value >> 3) & 0x0F;
  const unsigned mantissa = value & 0x07;
  if (exponent == 0)
    return (negative ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mantissa), -9);
  if (exponent == 0x0F && mantissa == 0x07) return std::nanf("");
  return (negative ? -1.0f : 1.0f) *
    std::ldexp(1.0f + static_cast<float>(mantissa) / 8.0f,
               static_cast<int>(exponent) - 7);
}

float
hostUE8M0(unsigned char value)
{
  return std::ldexp(1.0f, static_cast<int>(value) - 127);
}

float
bf16ToFloat(std::uint16_t value)
{
  const std::uint32_t bits = static_cast<std::uint32_t>(value) << 16;
  float result = 0.0f;
  std::memcpy(&result, &bits, sizeof(result));
  return result;
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s model.onnx customop.so\n", argv[0]);
    return 2;
  }
  try {
    constexpr std::int64_t TOKENS = 4;
    constexpr std::int64_t ROWS = 8;
    std::vector<std::uint8_t> table(static_cast<std::size_t>(ROWS) * 264);
    for (std::int64_t row = 0; row < ROWS; ++row) {
      for (std::int64_t index = 0; index < 256; ++index)
        table[static_cast<std::size_t>(row * 264 + index)] = 0x38;
      for (std::int64_t block = 0; block < 8; ++block)
        table[static_cast<std::size_t>(row * 264 + 256 + block)] =
          static_cast<std::uint8_t>(125 + (row % 3) * 2);
    }
    std::vector<std::int64_t> indices(static_cast<std::size_t>(TOKENS) * 24);
    for (std::int64_t token = 0; token < TOKENS; ++token)
      for (std::int64_t row = 0; row < 24; ++row)
        indices[static_cast<std::size_t>(token * 24 + row)] = (token + row) % ROWS;

    std::vector<float> expected(static_cast<std::size_t>(TOKENS) * 24 * 256);
    for (std::int64_t token = 0; token < TOKENS; ++token)
      for (std::int64_t row = 0; row < 24; ++row) {
        const auto tableRow = static_cast<std::size_t>(indices[token * 24 + row]);
        for (std::int64_t block = 0; block < 8; ++block) {
          const float scale = hostUE8M0(table[tableRow * 264 + 256 + block]);
          for (std::int64_t offset = 0; offset < 32; ++offset) {
            const auto value = block * 32 + offset;
            expected[static_cast<std::size_t>((token * 24 + row) * 256 + value)] =
              hostE4M3(table[tableRow * 264 + value]) * scale;
          }
        }
      }

    std::fprintf(stderr, "step env\n");
    Ort::Env environment(ORT_LOGGING_LEVEL_WARNING, "spec273-custom-op");
    Ort::SessionOptions options;
    void* library = nullptr;
    std::fprintf(stderr, "step register custom ops\n");
    Ort::ThrowOnError(Ort::GetApi().RegisterCustomOpsLibrary(options, argv[2], &library));
    std::fprintf(stderr, "step session\n");
    Ort::Session session(environment, argv[1], options);
    std::fprintf(stderr, "step run\n");
    Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    const std::vector<std::int64_t> indicesShape{TOKENS, 24};
    std::vector<std::int64_t> tableShape{ROWS * 264};
    std::vector<Ort::Value> inputs;
    inputs.push_back(Ort::Value::CreateTensor<std::int64_t>(
      memory, indices.data(), indices.size(), indicesShape.data(), indicesShape.size()));
    inputs.push_back(Ort::Value::CreateTensor<std::uint8_t>(
      memory, table.data(), table.size(), tableShape.data(), tableShape.size()));
    const char* inputNames[] = {"indices", "table"};
    const char* outputNames[] = {"gathered"};
    auto outputs = session.Run(Ort::RunOptions{nullptr}, inputNames, inputs.data(),
                               inputs.size(), outputNames, 1);
    const auto shape = outputs.front().GetTensorTypeAndShapeInfo().GetShape();
    const auto* data = outputs.front().GetTensorData<std::uint16_t>();
    std::size_t elements = 1;
    for (const auto dimension : shape) elements *= static_cast<std::size_t>(dimension);
    std::size_t mismatches = 0;
    for (std::size_t index = 0; index < elements; ++index) {
      if (std::fabs(bf16ToFloat(data[index]) - expected[index]) > 1e-2f) ++mismatches;
    }
    std::printf("ORT_CUSTOM_OP_PROBE elements=%zu mismatches=%zu outputs=%zu\n", elements,
                mismatches, outputs.size());
    return mismatches == 0 ? 0 : 1;
  }
  catch (const std::exception& error) {
    std::fprintf(stderr, "ORT_CUSTOM_OP_PROBE_FAILED %s\n", error.what());
    return 1;
  }
}
