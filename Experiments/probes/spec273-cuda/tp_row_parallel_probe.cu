// Spec 273 C12/T21 probe: two-rank row-parallel (K split) FP8 GEMM + reduction.
//
// The o_proj/down_proj shape shards the input K dimension per rank and the egress
// rank sums the partial outputs. Running the product kernel on each K shard and
// summing must equal the single-device full-K GEMM.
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
  constexpr std::uint64_t SHARD_K = K / RANKS;
  constexpr std::uint64_t KB = K / 32;
  std::uint32_t state = 20261201;
  std::vector<unsigned char> a(M * K), b(K * N);
  for (auto& value : a) value = nextByte(state);
  for (auto& value : b) value = nextByte(state);
  std::vector<unsigned char> aScales(M * KB), bScales(KB * (N / 32));
  for (auto& value : aScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  for (auto& value : bScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);

  unsigned char* deviceA = nullptr;
  unsigned char* deviceB = nullptr;
  unsigned char* deviceAScales = nullptr;
  unsigned char* deviceBScales = nullptr;
  float* deviceOut = nullptr;
  cudaMalloc(&deviceA, a.size());
  cudaMalloc(&deviceB, b.size());
  cudaMalloc(&deviceAScales, aScales.size());
  cudaMalloc(&deviceBScales, bScales.size());
  cudaMalloc(&deviceOut, M * N * sizeof(float));
  cudaMemcpy(deviceA, a.data(), a.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceB, b.data(), b.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceAScales, aScales.data(), aScales.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceBScales, bScales.data(), bScales.size(), cudaMemcpyHostToDevice);
  ndnsf_deepseek_fp8_gemm_cuda(deviceA, deviceB, deviceAScales, deviceBScales, deviceOut,
                               M, N, K, nullptr);
  cudaDeviceSynchronize();
  std::vector<float> full(M * N);
  cudaMemcpy(full.data(), deviceOut, full.size() * sizeof(float), cudaMemcpyDeviceToHost);

  std::vector<float> sum(M * N, 0.0f);
  for (std::uint64_t rank = 0; rank < RANKS; ++rank) {
    // A columns [rank*32, +32), one local A-scale block per row; B rows and the
    // matching B-scale K-block for this rank.
    std::vector<unsigned char> shardA(M * SHARD_K);
    std::vector<unsigned char> shardAScales(M);
    for (std::uint64_t row = 0; row < M; ++row) {
      for (std::uint64_t k = 0; k < SHARD_K; ++k)
        shardA[row * SHARD_K + k] = a[row * K + rank * SHARD_K + k];
      shardAScales[row] = aScales[row * KB + rank];
    }
    std::vector<unsigned char> shardB(SHARD_K * N);
    for (std::uint64_t k = 0; k < SHARD_K; ++k)
      for (std::uint64_t column = 0; column < N; ++column)
        shardB[k * N + column] = b[(rank * SHARD_K + k) * N + column];
    std::vector<unsigned char> shardBScales(N / 32);
    for (std::uint64_t columnBlock = 0; columnBlock < N / 32; ++columnBlock)
      shardBScales[columnBlock] = bScales[rank * (N / 32) + columnBlock];
    unsigned char* deviceShardA = nullptr;
    unsigned char* deviceShardB = nullptr;
    unsigned char* deviceShardAScales = nullptr;
    unsigned char* deviceShardBScales = nullptr;
    float* devicePartial = nullptr;
    cudaMalloc(&deviceShardA, shardA.size());
    cudaMalloc(&deviceShardB, shardB.size());
    cudaMalloc(&deviceShardAScales, shardAScales.size());
    cudaMalloc(&deviceShardBScales, shardBScales.size());
    cudaMalloc(&devicePartial, M * N * sizeof(float));
    cudaMemcpy(deviceShardA, shardA.data(), shardA.size(), cudaMemcpyHostToDevice);
    cudaMemcpy(deviceShardB, shardB.data(), shardB.size(), cudaMemcpyHostToDevice);
    cudaMemcpy(deviceShardAScales, shardAScales.data(), shardAScales.size(),
               cudaMemcpyHostToDevice);
    cudaMemcpy(deviceShardBScales, shardBScales.data(), shardBScales.size(),
               cudaMemcpyHostToDevice);
    ndnsf_deepseek_fp8_gemm_cuda(deviceShardA, deviceShardB, deviceShardAScales,
                                 deviceShardBScales, devicePartial, M, N, SHARD_K,
                                 nullptr);
    cudaDeviceSynchronize();
    std::vector<float> partial(M * N);
    cudaMemcpy(partial.data(), devicePartial, partial.size() * sizeof(float),
               cudaMemcpyDeviceToHost);
    for (std::size_t index = 0; index < sum.size(); ++index) sum[index] += partial[index];
    cudaFree(deviceShardA);
    cudaFree(deviceShardB);
    cudaFree(deviceShardAScales);
    cudaFree(deviceShardBScales);
    cudaFree(devicePartial);
  }
  cudaFree(deviceA);
  cudaFree(deviceB);
  cudaFree(deviceAScales);
  cudaFree(deviceBScales);
  cudaFree(deviceOut);

  std::size_t mismatches = 0;
  for (std::size_t index = 0; index < full.size(); ++index)
    if (std::fabs(sum[index] - full[index]) >
        1e-3f * (1.0f + std::fabs(full[index]))) ++mismatches;
  std::printf("TP_ROW_PARALLEL_PROBE ranks=%llu m=%llu n=%llu k=%llu elements=%zu "
              "mismatches=%zu\n",
              static_cast<unsigned long long>(RANKS),
              static_cast<unsigned long long>(M),
              static_cast<unsigned long long>(N),
              static_cast<unsigned long long>(K), full.size(), mismatches);
  return mismatches == 0 ? 0 : 1;
}
