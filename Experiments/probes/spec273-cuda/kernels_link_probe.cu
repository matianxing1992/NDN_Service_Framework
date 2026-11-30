// Spec 273 product-kernel link probe: compile together with
// NDNSF-DistributedInference/cpp/adapters/deepseek/cuda/deepseek-v41-cuda-kernels.cu
// and check the exported C ABI against the host reference semantics.
//
//   nvcc -arch=sm_89 -O2 -o kernels-link-probe kernels_link_probe.cu \
//        deepseek-v41-cuda-kernels.cu
#include <cuda_bf16.h>
#include <cuda_runtime.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

extern "C" {
cudaError_t ndnsf_deepseek_engram_gather_cuda(const std::int64_t*, const unsigned char*,
                                              void*, std::uint64_t, cudaStream_t);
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

float
hostE4M3(unsigned char value)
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
nibble(const std::vector<unsigned char>& bytes, std::uint64_t index)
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
main()
{
  int devices = 0;
  if (cudaGetDeviceCount(&devices) != cudaSuccess || devices == 0) {
    std::fprintf(stderr, "PROBE_CUDA_UNAVAILABLE\n");
    return 2;
  }
  cudaDeviceProp properties{};
  cudaGetDeviceProperties(&properties, 0);
  std::printf("DEVICE %s sm_%d%d\n", properties.name, properties.major, properties.minor);

  // EngramGather ABI: 8 rows x 264 encoded bytes, 32 tokens x 24 rows.
  constexpr std::uint64_t ROWS = 8;
  constexpr std::uint64_t TOKENS = 32;
  std::vector<unsigned char> table(ROWS * 264);
  for (std::uint64_t row = 0; row < ROWS; ++row) {
    for (std::uint64_t index = 0; index < 256; ++index)
      table[row * 264 + index] = 0x38;
    for (std::uint64_t block = 0; block < 8; ++block)
      table[row * 264 + 256 + block] = static_cast<unsigned char>(125 + (row % 3) * 2);
  }
  std::vector<std::int64_t> indices(TOKENS * 24);
  for (std::uint64_t token = 0; token < TOKENS; ++token)
    for (std::uint64_t row = 0; row < 24; ++row)
      indices[token * 24 + row] = static_cast<std::int64_t>((token + row) % ROWS);
  std::vector<float> expectedGather(TOKENS * 24 * 256);
  for (std::uint64_t token = 0; token < TOKENS; ++token)
    for (std::uint64_t row = 0; row < 24; ++row) {
      const auto tableRow = static_cast<std::uint64_t>(indices[token * 24 + row]);
      for (std::uint64_t block = 0; block < 8; ++block) {
        const float scale = hostUE8M0(table[tableRow * 264 + 256 + block]);
        for (std::uint64_t offset = 0; offset < 32; ++offset)
          expectedGather[(token * 24 + row) * 256 + block * 32 + offset] =
            hostE4M3(table[tableRow * 264 + block * 32 + offset]) * scale;
      }
    }
  std::int64_t* deviceIndices = nullptr;
  unsigned char* deviceTable = nullptr;
  __nv_bfloat16* deviceGather = nullptr;
  cudaMalloc(&deviceIndices, indices.size() * sizeof(std::int64_t));
  cudaMalloc(&deviceTable, table.size());
  cudaMalloc(&deviceGather, expectedGather.size() * sizeof(__nv_bfloat16));
  cudaMemcpy(deviceIndices, indices.data(), indices.size() * sizeof(std::int64_t),
             cudaMemcpyHostToDevice);
  cudaMemcpy(deviceTable, table.data(), table.size(), cudaMemcpyHostToDevice);
  const auto gatherStatus = ndnsf_deepseek_engram_gather_cuda(
    deviceIndices, deviceTable, deviceGather, TOKENS, nullptr);
  cudaDeviceSynchronize();
  std::vector<__nv_bfloat16> gather(expectedGather.size());
  cudaMemcpy(gather.data(), deviceGather, gather.size() * sizeof(__nv_bfloat16),
             cudaMemcpyDeviceToHost);
  std::size_t gatherMismatch = 0;
  for (std::size_t index = 0; index < gather.size(); ++index) {
    const auto actual = __bfloat162float(gather[index]);
    if (std::fabs(actual - expectedGather[index]) > 1e-3f) ++gatherMismatch;
  }

  // FP8 / FP4 ABI with random tensors.
  constexpr std::uint64_t M = 4, N = 64, K = 64;
  std::uint32_t state = 12345;
  std::vector<unsigned char> a(M * K), b(K * N);
  for (auto& value : a) value = nextByte(state);
  for (auto& value : b) value = nextByte(state);
  std::vector<unsigned char> aScales(M * K / 32), bScales(K / 32 * N / 32);
  for (auto& value : aScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  for (auto& value : bScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  std::vector<float> expectedFP8(M * N, 0.0f);
  for (std::uint64_t row = 0; row < M; ++row)
    for (std::uint64_t column = 0; column < N; ++column) {
      float sum = 0.0f;
      for (std::uint64_t block = 0; block < K / 32; ++block) {
        const float aScale = hostUE8M0(aScales[row * (K / 32) + block]);
        const float bScale = hostUE8M0(bScales[block * (N / 32) + column / 32]);
        float blockSum = 0.0f;
        for (std::uint64_t offset = 0; offset < 32; ++offset) {
          const auto index = block * 32 + offset;
          blockSum += hostE4M3(a[row * K + index]) * hostE4M3(b[index * N + column]);
        }
        sum += blockSum * aScale * bScale;
      }
      expectedFP8[row * N + column] = sum;
    }
  std::vector<unsigned char> packedA(M * K / 2), packedB(K * N / 2);
  for (auto& value : packedA) value = nextByte(state);
  for (auto& value : packedB) value = nextByte(state);
  std::vector<unsigned char> packedAScales(M * K / 32), packedBScales(K / 32 * N);
  for (auto& value : packedAScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  for (auto& value : packedBScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  std::vector<float> expectedFP4(M * N, 0.0f);
  for (std::uint64_t row = 0; row < M; ++row)
    for (std::uint64_t column = 0; column < N; ++column) {
      float sum = 0.0f;
      for (std::uint64_t block = 0; block < K / 32; ++block) {
        const float aScale = hostUE8M0(packedAScales[row * (K / 32) + block]);
        const float bScale = hostUE8M0(packedBScales[block * N + column]);
        float blockSum = 0.0f;
        for (std::uint64_t offset = 0; offset < 32; ++offset) {
          const auto index = block * 32 + offset;
          blockSum += hostE2M1(nibble(packedA, row * K + index)) *
                      hostE2M1(nibble(packedB, index * N + column));
        }
        sum += blockSum * aScale * bScale;
      }
      expectedFP4[row * N + column] = sum;
    }
  unsigned char* deviceA = nullptr;
  unsigned char* deviceB = nullptr;
  unsigned char* deviceAScales = nullptr;
  unsigned char* deviceBScales = nullptr;
  float* deviceOut = nullptr;
  cudaMalloc(&deviceA, M * K);
  cudaMalloc(&deviceB, K * N);
  cudaMalloc(&deviceAScales, M * K / 32);
  cudaMalloc(&deviceBScales, K / 32 * N);
  cudaMalloc(&deviceOut, M * N * sizeof(float));
  cudaMemcpy(deviceA, a.data(), a.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceB, b.data(), b.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceAScales, aScales.data(), aScales.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceBScales, bScales.data(), bScales.size(), cudaMemcpyHostToDevice);
  const auto fp8Status = ndnsf_deepseek_fp8_gemm_cuda(deviceA, deviceB, deviceAScales,
                                                      deviceBScales, deviceOut, M, N, K,
                                                      nullptr);
  cudaDeviceSynchronize();
  std::vector<float> fp8(M * N);
  cudaMemcpy(fp8.data(), deviceOut, M * N * sizeof(float), cudaMemcpyDeviceToHost);
  cudaMemcpy(deviceA, packedA.data(), packedA.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceB, packedB.data(), packedB.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceAScales, packedAScales.data(), packedAScales.size(),
             cudaMemcpyHostToDevice);
  cudaMemcpy(deviceBScales, packedBScales.data(), packedBScales.size(),
             cudaMemcpyHostToDevice);
  const auto fp4Status = ndnsf_deepseek_fp4_gemm_cuda(deviceA, deviceB, deviceAScales,
                                                      deviceBScales, deviceOut, M, N, K,
                                                      nullptr);
  cudaDeviceSynchronize();
  std::vector<float> fp4(M * N);
  cudaMemcpy(fp4.data(), deviceOut, M * N * sizeof(float), cudaMemcpyDeviceToHost);
  cudaFree(deviceIndices);
  cudaFree(deviceTable);
  cudaFree(deviceGather);
  cudaFree(deviceA);
  cudaFree(deviceB);
  cudaFree(deviceAScales);
  cudaFree(deviceBScales);
  cudaFree(deviceOut);
  if (gatherStatus != cudaSuccess || fp8Status != cudaSuccess || fp4Status != cudaSuccess) {
    std::fprintf(stderr, "PROBE_LAUNCH_FAILED\n");
    return 1;
  }
  std::size_t fp8Mismatch = 0;
  std::size_t fp4Mismatch = 0;
  for (std::size_t index = 0; index < fp8.size(); ++index) {
    if (std::fabs(fp8[index] - expectedFP8[index]) >
        1e-3f * (1.0f + std::fabs(expectedFP8[index]))) ++fp8Mismatch;
    if (std::fabs(fp4[index] - expectedFP4[index]) >
        1e-3f * (1.0f + std::fabs(expectedFP4[index]))) ++fp4Mismatch;
  }
  std::printf("KERNELS_LINK_PROBE gather_mismatch=%zu fp8_mismatch=%zu fp4_mismatch=%zu\n",
              gatherMismatch, fp8Mismatch, fp4Mismatch);
  return (gatherMismatch == 0 && fp8Mismatch == 0 && fp4Mismatch == 0) ? 0 : 1;
}
