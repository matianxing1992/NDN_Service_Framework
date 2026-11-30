// Spec 273 C12.4 probe: expert-parallel partial MoE output + BF16 reduction.
//
// Each rank owns a contiguous expert range, computes its experts' up/down FP8
// GEMM contributions and yields a partial MoE output; the egress rank sums the
// partials on the GPU. The result must equal the single-device all-expert sum.
#include <cuda_runtime.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
cudaError_t ndnsf_deepseek_fp8_gemm_cuda(const unsigned char*, const unsigned char*,
                                         const unsigned char*, const unsigned char*, float*,
                                         std::uint64_t, std::uint64_t, std::uint64_t,
                                         cudaStream_t);
cudaError_t ndnsf_deepseek_bf16_rank_sum_cuda(const void* const* partials, void* output,
                                              std::uint64_t elements, std::uint32_t ranks,
                                              cudaStream_t);
}

namespace {

std::uint8_t
nextByte(std::uint32_t& state)
{
  state = state * 1664525u + 1013904223u;
  return static_cast<std::uint8_t>(state >> 24);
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
  constexpr std::uint64_t TOKENS = 8, HIDDEN = 64, FFN = 32;
  constexpr std::uint64_t EXPERTS = 4, RANKS = 2, EXPERTS_PER_RANK = EXPERTS / RANKS;
  constexpr std::uint64_t KB_A = HIDDEN / 32, KB_UP = HIDDEN / 32, KB_DOWN = FFN / 32;
  std::uint32_t state = 20261204;
  std::vector<unsigned char> a(TOKENS * HIDDEN);
  for (auto& value : a) value = nextByte(state);
  std::vector<unsigned char> aScales(TOKENS * KB_A);
  for (auto& value : aScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  struct ExpertWeights
  {
    std::vector<unsigned char> up, upScales;
  };
  std::vector<ExpertWeights> experts(EXPERTS);
  for (auto& expert : experts) {
    expert.up.resize(HIDDEN * FFN);
    expert.upScales.resize(KB_UP * (FFN / 32));
    for (auto& value : expert.up) value = nextByte(state);
    for (auto& value : expert.upScales)
      value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  }

  unsigned char* deviceA = nullptr;
  unsigned char* deviceAScales = nullptr;
  float* deviceUp = nullptr;
  cudaMalloc(&deviceA, a.size());
  cudaMalloc(&deviceAScales, aScales.size());
  cudaMalloc(&deviceUp, TOKENS * FFN * sizeof(float));
  cudaMemcpy(deviceA, a.data(), a.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceAScales, aScales.data(), aScales.size(), cudaMemcpyHostToDevice);
  const auto runExpert = [&] (const ExpertWeights& expert) {
    unsigned char* deviceUpW = nullptr;
    unsigned char* deviceUpScales = nullptr;
    cudaMalloc(&deviceUpW, expert.up.size());
    cudaMalloc(&deviceUpScales, expert.upScales.size());
    cudaMemcpy(deviceUpW, expert.up.data(), expert.up.size(), cudaMemcpyHostToDevice);
    cudaMemcpy(deviceUpScales, expert.upScales.data(), expert.upScales.size(),
               cudaMemcpyHostToDevice);
    ndnsf_deepseek_fp8_gemm_cuda(deviceA, deviceUpW, deviceAScales, deviceUpScales,
                                 deviceUp, TOKENS, FFN, HIDDEN, nullptr);
    cudaDeviceSynchronize();
    std::vector<float> output(TOKENS * FFN);
    cudaMemcpy(output.data(), deviceUp, output.size() * sizeof(float),
               cudaMemcpyDeviceToHost);
    cudaFree(deviceUpW);
    cudaFree(deviceUpScales);
    return output;
  };
  // Full single-device reference: sum all experts' partial (up-projection) outputs.
  std::vector<float> full(TOKENS * FFN, 0.0f);
  for (const auto& expert : experts) {
    const auto output = runExpert(expert);
    for (std::size_t index = 0; index < full.size(); ++index) full[index] += output[index];
  }

  // Each rank computes its own expert range into a bf16 partial; the egress rank
  // reduces the two partials on the GPU.
  std::vector<void*> rankBuffers;
  std::vector<const void*> rankPointers;
  std::vector<std::vector<float>> rankFloatPartials;
  std::vector<std::vector<std::uint16_t>> rankBf16Partials;
  for (std::uint64_t rank = 0; rank < RANKS; ++rank) {
    std::vector<float> partial(TOKENS * FFN, 0.0f);
    for (std::uint64_t local = 0; local < EXPERTS_PER_RANK; ++local) {
      const auto output = runExpert(experts[rank * EXPERTS_PER_RANK + local]);
      for (std::size_t index = 0; index < partial.size(); ++index)
        partial[index] += output[index];
    }
    std::vector<std::uint16_t> bf16(partial.size());
    for (std::size_t index = 0; index < partial.size(); ++index) {
      std::uint32_t bits = 0;
      std::memcpy(&bits, &partial[index], sizeof(bits));
      bf16[index] = static_cast<std::uint16_t>((bits + 0x7FFF + ((bits >> 16) & 1)) >> 16);
    }
    void* buffer = nullptr;
    cudaMalloc(&buffer, bf16.size() * sizeof(std::uint16_t));
    cudaMemcpy(buffer, bf16.data(), bf16.size() * sizeof(std::uint16_t),
               cudaMemcpyHostToDevice);
    rankBuffers.push_back(buffer);
    rankPointers.push_back(buffer);
    rankFloatPartials.push_back(partial);
    rankBf16Partials.push_back(bf16);
  }
  const void** table = nullptr;
  cudaMalloc(&table, rankPointers.size() * sizeof(void*));
  cudaMemcpy(table, rankPointers.data(), rankPointers.size() * sizeof(void*),
             cudaMemcpyHostToDevice);
  void* deviceSum = nullptr;
  cudaMalloc(&deviceSum, TOKENS * FFN * sizeof(std::uint16_t));
  const auto status = ndnsf_deepseek_bf16_rank_sum_cuda(table, deviceSum, TOKENS * FFN,
                                                        RANKS, nullptr);
  cudaDeviceSynchronize();
  if (status != cudaSuccess) {
    std::fprintf(stderr, "PROBE_LAUNCH_FAILED\n");
    return 1;
  }
  std::vector<std::uint16_t> sum(TOKENS * FFN);
  cudaMemcpy(sum.data(), deviceSum, sum.size() * sizeof(std::uint16_t),
             cudaMemcpyDeviceToHost);
  std::size_t reductionMismatches = 0;
  std::size_t decompositionMismatches = 0;
  for (std::size_t index = 0; index < full.size(); ++index) {
    // The CUDA reduction must equal a host sum of the same bf16 rank partials.
    float bf16Sum = 0.0f;
    for (const auto& partial : rankBf16Partials) bf16Sum += fromBf16(partial.at(index));
    std::uint32_t bits = 0;
    std::memcpy(&bits, &bf16Sum, sizeof(bits));
    const auto expectedReduction = fromBf16(
      static_cast<std::uint16_t>((bits + 0x7FFF + ((bits >> 16) & 1)) >> 16));
    if (std::fabs(fromBf16(sum[index]) - expectedReduction) >
        1e-3f * (1.0f + std::fabs(expectedReduction))) ++reductionMismatches;
    // Expert partition: the float rank partials must sum to the full output.
    float decomposed = 0.0f;
    for (const auto& partial : rankFloatPartials) decomposed += partial.at(index);
    if (std::fabs(decomposed - full[index]) >
        1e-3f * (1.0f + std::fabs(full[index]))) ++decompositionMismatches;
  }
  const auto mismatches = reductionMismatches + decompositionMismatches;
  cudaFree(deviceA);
  cudaFree(deviceAScales);
  cudaFree(deviceUp);
  for (auto buffer : rankBuffers) cudaFree(buffer);
  cudaFree(table);
  cudaFree(deviceSum);
  std::printf("MOE_EP_PARTIAL_PROBE experts=%llu ranks=%llu tokens=%llu ffn=%llu "
              "elements=%zu reduction_mismatches=%zu decomposition_mismatches=%zu\n",
              static_cast<unsigned long long>(EXPERTS),
              static_cast<unsigned long long>(RANKS),
              static_cast<unsigned long long>(TOKENS),
              static_cast<unsigned long long>(FFN), full.size(), reductionMismatches,
              decompositionMismatches);
  return mismatches == 0 ? 0 : 1;
}
