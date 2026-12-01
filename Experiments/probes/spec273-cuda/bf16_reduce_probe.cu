// Spec 273 C12 probe: BF16 rank reduction on CUDA (no host floating-point sum).
#include <cuda_bf16.h>
#include <cuda_runtime.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <vector>

extern "C" {
cudaError_t ndnsf_deepseek_bf16_rank_sum_cuda(const void* const* partials, void* output,
                                              std::uint64_t elements, std::uint32_t ranks,
                                              cudaStream_t stream);
}

namespace {

std::uint16_t
toBf16(float value)
{
  std::uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  const auto rounded = bits + 0x7FFF + ((bits >> 16) & 1);
  return static_cast<std::uint16_t>(rounded >> 16);
}

float
fromBf16(std::uint16_t value)
{
  const std::uint32_t bits = static_cast<std::uint32_t>(value) << 16;
  float result = 0.0f;
  std::memcpy(&result, &bits, sizeof(result));
  return result;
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
  constexpr std::uint64_t ELEMENTS = 6144;  // 24 rows x 256 bf16 values
  constexpr std::uint32_t RANKS = 4;
  std::uint32_t state = 20261202;
  std::vector<std::vector<std::uint16_t>> hostPartials(RANKS);
  std::vector<const void*> devicePointers;
  std::vector<void*> deviceBuffers;
  for (std::uint32_t rank = 0; rank < RANKS; ++rank) {
    hostPartials[rank].resize(ELEMENTS);
    for (auto& value : hostPartials[rank]) {
      state = state * 1664525u + 1013904223u;
      const float sample = static_cast<float>((state >> 8) % 2000) / 1000.0f - 1.0f;
      value = toBf16(sample);
    }
    void* buffer = nullptr;
    cudaMalloc(&buffer, ELEMENTS * sizeof(std::uint16_t));
    cudaMemcpy(buffer, hostPartials[rank].data(), ELEMENTS * sizeof(std::uint16_t),
               cudaMemcpyHostToDevice);
    deviceBuffers.push_back(buffer);
    devicePointers.push_back(buffer);
  }
  const void** devicePointerTable = nullptr;
  cudaMalloc(&devicePointerTable, devicePointers.size() * sizeof(void*));
  cudaMemcpy(devicePointerTable, devicePointers.data(),
             devicePointers.size() * sizeof(void*), cudaMemcpyHostToDevice);
  void* deviceOutput = nullptr;
  cudaMalloc(&deviceOutput, ELEMENTS * sizeof(std::uint16_t));
  const auto status = ndnsf_deepseek_bf16_rank_sum_cuda(
    devicePointerTable, deviceOutput, ELEMENTS, RANKS, nullptr);
  cudaDeviceSynchronize();
  if (status != cudaSuccess) {
    std::fprintf(stderr, "PROBE_LAUNCH_FAILED\n");
    return 1;
  }
  std::vector<std::uint16_t> output(ELEMENTS);
  cudaMemcpy(output.data(), deviceOutput, ELEMENTS * sizeof(std::uint16_t),
             cudaMemcpyDeviceToHost);
  std::size_t mismatches = 0;
  for (std::uint64_t index = 0; index < ELEMENTS; ++index) {
    float expected = 0.0f;
    for (std::uint32_t rank = 0; rank < RANKS; ++rank)
      expected += fromBf16(hostPartials[rank][index]);
    const auto expectedBf16 = fromBf16(toBf16(expected));
    const auto actual = fromBf16(output[index]);
    if (std::fabs(actual - expectedBf16) > 1e-3f * (1.0f + std::fabs(expectedBf16)))
      ++mismatches;
  }
  for (auto buffer : deviceBuffers) cudaFree(buffer);
  cudaFree(devicePointerTable);
  cudaFree(deviceOutput);
  std::printf("BF16_RANK_SUM_PROBE ranks=%u elements=%llu mismatches=%zu\n", RANKS,
              static_cast<unsigned long long>(ELEMENTS), mismatches);
  return mismatches == 0 ? 0 : 1;
}
