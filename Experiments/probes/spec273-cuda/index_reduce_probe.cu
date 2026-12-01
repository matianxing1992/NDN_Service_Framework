// Spec 273 C12 probe: rank index-score reduction + top-k on CUDA.
#include <cuda_runtime.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
cudaError_t ndnsf_deepseek_index_reduce_topk_cuda(
  const float* const* partials, float* reduced, std::int32_t* indices,
  std::uint64_t tokens, std::uint64_t candidates, std::uint32_t k,
  std::uint32_t ranks, cudaStream_t stream);
}

int
main()
{
  int devices = 0;
  if (cudaGetDeviceCount(&devices) != cudaSuccess || devices == 0) {
    std::fprintf(stderr, "PROBE_CUDA_UNAVAILABLE\n");
    return 2;
  }
  constexpr std::uint64_t TOKENS = 8, CANDIDATES = 64;
  constexpr std::uint32_t K = 6, RANKS = 2;
  std::uint32_t state = 20261203;
  std::vector<std::vector<float>> hostPartials(RANKS,
    std::vector<float>(TOKENS * CANDIDATES));
  for (auto& partial : hostPartials) {
    for (std::uint64_t index = 0; index < TOKENS * CANDIDATES; ++index) {
      state = state * 1664525u + 1013904223u;
      // Coarse values produce equal scores so the tie rule is exercised.
      partial[index] = static_cast<float>((state >> 12) % 5) / 4.0f;
    }
  }
  std::vector<const void*> devicePointers;
  std::vector<void*> deviceBuffers;
  for (const auto& partial : hostPartials) {
    void* buffer = nullptr;
    cudaMalloc(&buffer, partial.size() * sizeof(float));
    cudaMemcpy(buffer, partial.data(), partial.size() * sizeof(float),
               cudaMemcpyHostToDevice);
    deviceBuffers.push_back(buffer);
    devicePointers.push_back(buffer);
  }
  const void** devicePointerTable = nullptr;
  cudaMalloc(&devicePointerTable, devicePointers.size() * sizeof(void*));
  cudaMemcpy(devicePointerTable, devicePointers.data(),
             devicePointers.size() * sizeof(void*), cudaMemcpyHostToDevice);
  float* deviceReduced = nullptr;
  std::int32_t* deviceIndices = nullptr;
  cudaMalloc(&deviceReduced, TOKENS * CANDIDATES * sizeof(float));
  cudaMalloc(&deviceIndices, TOKENS * K * sizeof(std::int32_t));
  const auto typedTable = reinterpret_cast<const float* const*>(
    const_cast<const void**>(devicePointerTable));
  const auto status = ndnsf_deepseek_index_reduce_topk_cuda(
    typedTable, deviceReduced, deviceIndices, TOKENS, CANDIDATES, K, RANKS, nullptr);
  cudaDeviceSynchronize();
  if (status != cudaSuccess) {
    std::fprintf(stderr, "PROBE_LAUNCH_FAILED\n");
    return 1;
  }
  std::vector<float> reduced(TOKENS * CANDIDATES);
  std::vector<std::int32_t> indices(TOKENS * K);
  cudaMemcpy(reduced.data(), deviceReduced, reduced.size() * sizeof(float),
             cudaMemcpyDeviceToHost);
  cudaMemcpy(indices.data(), deviceIndices, indices.size() * sizeof(std::int32_t),
             cudaMemcpyDeviceToHost);

  std::size_t valueMismatches = 0;
  std::size_t indexMismatches = 0;
  for (std::uint64_t token = 0; token < TOKENS; ++token) {
    std::vector<float> expected(CANDIDATES, 0.0f);
    for (std::uint64_t candidate = 0; candidate < CANDIDATES; ++candidate)
      for (std::uint32_t rank = 0; rank < RANKS; ++rank)
        expected[candidate] += hostPartials[rank][token * CANDIDATES + candidate];
    for (std::uint64_t candidate = 0; candidate < CANDIDATES; ++candidate)
      if (reduced[token * CANDIDATES + candidate] != expected[candidate])
        ++valueMismatches;
    std::vector<std::int32_t> expectedTop;
    for (std::uint32_t slot = 0; slot < K; ++slot) {
      std::int32_t best = -1;
      float bestValue = 0.0f;
      for (std::uint64_t candidate = 0; candidate < CANDIDATES; ++candidate) {
        bool already = false;
        for (auto chosen : expectedTop)
          if (chosen == static_cast<std::int32_t>(candidate)) already = true;
        if (already) continue;
        const float value = expected[candidate];
        if (best < 0 || value > bestValue ||
            (value == bestValue && candidate < static_cast<std::uint64_t>(best))) {
          best = static_cast<std::int32_t>(candidate);
          bestValue = value;
        }
      }
      expectedTop.push_back(best);
    }
    for (std::uint32_t slot = 0; slot < K; ++slot)
      if (indices[token * K + slot] != expectedTop[slot]) ++indexMismatches;
  }
  for (auto buffer : deviceBuffers) cudaFree(buffer);
  cudaFree(devicePointerTable);
  cudaFree(deviceReduced);
  cudaFree(deviceIndices);
  std::printf("INDEX_REDUCE_TOPK_PROBE tokens=%llu candidates=%llu k=%u ranks=%u "
              "value_mismatches=%zu index_mismatches=%zu\n",
              static_cast<unsigned long long>(TOKENS),
              static_cast<unsigned long long>(CANDIDATES), K, RANKS,
              valueMismatches, indexMismatches);
  return (valueMismatches == 0 && indexMismatches == 0) ? 0 : 1;
}
