// Spec 273 C15 FP8/FP4 GEMM CUDA custom-op probe.
#include <onnxruntime_cxx_api.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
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
hostE2M1(unsigned char nibble)
{
  const float magnitudes[8] = {0.0f, 0.5f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f, 6.0f};
  const bool negative = (nibble & 0x08) != 0;
  const float magnitude = magnitudes[nibble & 0x07];
  return negative ? -magnitude : magnitude;
}

float
hostUE8M0(unsigned char value)
{
  return std::ldexp(1.0f, static_cast<int>(value) - 127);
}

unsigned char
nibble(const std::vector<unsigned char>& bytes, std::size_t index)
{
  const auto byte = bytes[index / 2];
  return static_cast<unsigned char>((index % 2 == 0) ? (byte & 0x0F) : ((byte >> 4) & 0x0F));
}

std::uint8_t
nextByte(std::uint32_t& state)
{
  state = state * 1664525u + 1013904223u;
  return static_cast<std::uint8_t>(state >> 24);
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc != 4) {
    std::fprintf(stderr, "usage: %s fp8|fp4 model.onnx customop.so\n", argv[0]);
    return 2;
  }
  try {
    const bool fp4 = std::string(argv[1]) == "fp4";
    constexpr std::uint64_t M = 4, N = 64, K = 64;
    std::uint32_t state = 12345;
    std::vector<unsigned char> a(fp4 ? M * K / 2 : M * K);
    std::vector<unsigned char> b(fp4 ? K * N / 2 : K * N);
    for (auto& value : a) value = nextByte(state);
    for (auto& value : b) value = nextByte(state);
    std::vector<unsigned char> aScales(M * K / 32);
    std::vector<unsigned char> bScales(fp4 ? (K / 32) * N : (K / 32) * (N / 32));
    for (auto& value : aScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
    for (auto& value : bScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);

    std::vector<float> expected(M * N, 0.0f);
    for (std::uint64_t row = 0; row < M; ++row)
      for (std::uint64_t column = 0; column < N; ++column) {
        float sum = 0.0f;
        for (std::uint64_t block = 0; block < K / 32; ++block) {
          const float aScale = hostUE8M0(aScales[row * (K / 32) + block]);
          const float bScale = fp4 ? hostUE8M0(bScales[block * N + column])
                                   : hostUE8M0(bScales[block * (N / 32) + column / 32]);
          float blockSum = 0.0f;
          for (std::uint64_t offset = 0; offset < 32; ++offset) {
            const auto index = block * 32 + offset;
            const float av = fp4 ? hostE2M1(nibble(a, row * K + index))
                                 : hostE4M3(a[row * K + index]);
            const float bv = fp4 ? hostE2M1(nibble(b, index * N + column))
                                 : hostE4M3(b[index * N + column]);
            blockSum += av * bv;
          }
          sum += blockSum * aScale * bScale;
        }
        expected[row * N + column] = sum;
      }

    Ort::Env environment(ORT_LOGGING_LEVEL_WARNING, "spec273-quant-cuda-op");
    Ort::SessionOptions options;
    OrtCUDAProviderOptions cuda{};
    cuda.device_id = 0;
    options.AppendExecutionProvider_CUDA(cuda);
    void* library = nullptr;
    Ort::ThrowOnError(Ort::GetApi().RegisterCustomOpsLibrary(options, argv[3], &library));
    Ort::Session session(environment, argv[2], options);
    Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Ort::Value> inputs;
    const std::vector<int64_t> aShape{fp4 ? static_cast<int64_t>(M) : static_cast<int64_t>(M),
                                      fp4 ? static_cast<int64_t>(K / 2) : static_cast<int64_t>(K)};
    const std::vector<int64_t> bShape{static_cast<int64_t>(K),
                                      fp4 ? static_cast<int64_t>(N / 2) : static_cast<int64_t>(N)};
    const std::vector<int64_t> aScalesShape{static_cast<int64_t>(M), 2};
    const std::vector<int64_t> bScalesShape{2, fp4 ? static_cast<int64_t>(N)
                                                   : static_cast<int64_t>(N / 32)};
    inputs.push_back(Ort::Value::CreateTensor<std::uint8_t>(
      memory, a.data(), a.size(), aShape.data(), aShape.size()));
    inputs.push_back(Ort::Value::CreateTensor<std::uint8_t>(
      memory, b.data(), b.size(), bShape.data(), bShape.size()));
    inputs.push_back(Ort::Value::CreateTensor<std::uint8_t>(
      memory, aScales.data(), aScales.size(), aScalesShape.data(), aScalesShape.size()));
    inputs.push_back(Ort::Value::CreateTensor<std::uint8_t>(
      memory, bScales.data(), bScales.size(), bScalesShape.data(), bScalesShape.size()));
    const char* inputNames[] = {"a", "b", "aScales", "bScales"};
    const char* outputNames[] = {"c"};
    auto outputs = session.Run(Ort::RunOptions{nullptr}, inputNames, inputs.data(),
                               inputs.size(), outputNames, 1);
    const auto* data = outputs.front().GetTensorData<float>();
    std::size_t mismatches = 0;
    for (std::size_t index = 0; index < expected.size(); ++index) {
      if (std::fabs(data[index] - expected[index]) >
          1e-3f * (1.0f + std::fabs(expected[index]))) ++mismatches;
    }
    std::printf("ORT_%s_GEMM_CUDA_PROBE elements=%zu mismatches=%zu\n",
                fp4 ? "FP4" : "FP8", expected.size(), mismatches);
    return mismatches == 0 ? 0 : 1;
  }
  catch (const std::exception& error) {
    std::fprintf(stderr, "ORT_QUANT_CUDA_PROBE_FAILED %s\n", error.what());
    return 1;
  }
}
