// Spec 273 C12/T21 probe: two-rank tensor-parallel column split of an FP8 GEMM.
//
// Each rank owns half of the output columns and its own 32x32 B-scale columns.
// Running the product CUDA kernel per rank and summing the partial outputs must
// equal the single-device full GEMM (the C12 dense column-parallel reduction
// contract), so a silent scale-axis or shard-boundary error is visible.
#include <cuda_runtime.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

extern "C" {
cudaError_t ndnsf_deepseek_fp8_gemm_cuda(const unsigned char*, const unsigned char*,
                                         const unsigned char*, const unsigned char*, float*,
                                         std::uint64_t, std::uint64_t, std::uint64_t,
                                         cudaStream_t);
}

namespace {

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
  constexpr std::uint64_t M = 4, N = 64, K = 64, RANKS = 2;
  constexpr std::uint64_t SHARD_N = N / RANKS;
  constexpr std::uint64_t KB = K / 32;
  constexpr std::uint64_t COLUMN_BLOCKS = N / 32;
  constexpr std::uint64_t SHARD_BLOCKS = SHARD_N / 32;
  std::uint32_t state = 20261130;
  std::vector<unsigned char> a(M * K), b(K * N);
  for (auto& value : a) value = nextByte(state);
  for (auto& value : b) value = nextByte(state);
  std::vector<unsigned char> aScales(M * KB), bScales(KB * COLUMN_BLOCKS);
  for (auto& value : aScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  for (auto& value : bScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);

  unsigned char* deviceA = nullptr;
  unsigned char* deviceFullB = nullptr;
  unsigned char* deviceAScales = nullptr;
  unsigned char* deviceFullBScales = nullptr;
  float* deviceFull = nullptr;
  cudaMalloc(&deviceA, a.size());
  cudaMalloc(&deviceFullB, b.size());
  cudaMalloc(&deviceAScales, aScales.size());
  cudaMalloc(&deviceFullBScales, bScales.size());
  cudaMalloc(&deviceFull, M * N * sizeof(float));
  cudaMemcpy(deviceA, a.data(), a.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceFullB, b.data(), b.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceAScales, aScales.data(), aScales.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceFullBScales, bScales.data(), bScales.size(), cudaMemcpyHostToDevice);
  ndnsf_deepseek_fp8_gemm_cuda(deviceA, deviceFullB, deviceAScales, deviceFullBScales,
                               deviceFull, M, N, K, nullptr);
  cudaDeviceSynchronize();
  std::vector<float> full(M * N);
  cudaMemcpy(full.data(), deviceFull, full.size() * sizeof(float), cudaMemcpyDeviceToHost);

  // Each rank materializes its own column shard and scale columns, runs the same
  // kernel and contributes a partial output that the egress rank sums once.
  std::vector<float> partialSum(M * N, 0.0f);
  for (std::uint64_t rank = 0; rank < RANKS; ++rank) {
    std::vector<unsigned char> shardB(K * SHARD_N);
    for (std::uint64_t k = 0; k < K; ++k)
      for (std::uint64_t column = 0; column < SHARD_N; ++column)
        shardB[k * SHARD_N + column] = b[k * N + rank * SHARD_N + column];
    std::vector<unsigned char> shardScales(KB * SHARD_BLOCKS);
    for (std::uint64_t block = 0; block < KB; ++block)
      for (std::uint64_t columnBlock = 0; columnBlock < SHARD_BLOCKS; ++columnBlock)
        shardScales[block * SHARD_BLOCKS + columnBlock] =
          bScales[block * COLUMN_BLOCKS + rank * SHARD_BLOCKS + columnBlock];
    unsigned char* deviceB = nullptr;
    unsigned char* deviceScales = nullptr;
    float* devicePartial = nullptr;
    cudaMalloc(&deviceB, shardB.size());
    cudaMalloc(&deviceScales, shardScales.size());
    cudaMalloc(&devicePartial, M * SHARD_N * sizeof(float));
    cudaMemcpy(deviceB, shardB.data(), shardB.size(), cudaMemcpyHostToDevice);
    cudaMemcpy(deviceScales, shardScales.data(), shardScales.size(),
               cudaMemcpyHostToDevice);
    ndnsf_deepseek_fp8_gemm_cuda(deviceA, deviceB, deviceAScales, deviceScales,
                                 devicePartial, M, SHARD_N, K, nullptr);
    cudaDeviceSynchronize();
    std::vector<float> partial(M * SHARD_N);
    cudaMemcpy(partial.data(), devicePartial, partial.size() * sizeof(float),
               cudaMemcpyDeviceToHost);
    for (std::uint64_t row = 0; row < M; ++row)
      for (std::uint64_t column = 0; column < SHARD_N; ++column)
        partialSum[row * N + rank * SHARD_N + column] =
          partial[row * SHARD_N + column];
    cudaFree(deviceB);
    cudaFree(deviceScales);
    cudaFree(devicePartial);
  }
  cudaFree(deviceA);
  cudaFree(deviceFullB);
  cudaFree(deviceAScales);
  cudaFree(deviceFullBScales);
  cudaFree(deviceFull);

  std::size_t mismatches = 0;
  for (std::size_t index = 0; index < full.size(); ++index)
    if (std::fabs(partialSum[index] - full[index]) >
        1e-3f * (1.0f + std::fabs(full[index]))) ++mismatches;
  std::printf("TP_COLUMN_SPLIT_PROBE ranks=%llu m=%llu n=%llu k=%llu elements=%zu "
              "mismatches=%zu\n",
              static_cast<unsigned long long>(RANKS),
              static_cast<unsigned long long>(M),
              static_cast<unsigned long long>(N),
              static_cast<unsigned long long>(K), full.size(), mismatches);
  return mismatches == 0 ? 0 : 1;
}
