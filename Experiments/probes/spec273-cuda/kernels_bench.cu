// Spec 273 experiment probe: GPU timing of the product C13/C15 kernels.
#include <cuda_bf16.h>
#include <cuda_runtime.h>

#include <cstdint>
#include <cstdio>
#include <functional>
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
cudaError_t ndnsf_deepseek_bf16_rank_sum_cuda(const void* const* partials, void* output,
                                              std::uint64_t elements, std::uint32_t ranks,
                                              cudaStream_t);
}

namespace {

double
timeMs(const std::function<void()>& launch, std::uint32_t iterations)
{
  cudaEvent_t start, stop;
  cudaEventCreate(&start);
  cudaEventCreate(&stop);
  // Warm up once before timing.
  launch();
  cudaDeviceSynchronize();
  cudaEventRecord(start);
  for (std::uint32_t iteration = 0; iteration < iterations; ++iteration) launch();
  cudaEventRecord(stop);
  cudaEventSynchronize(stop);
  float elapsed = 0.0f;
  cudaEventElapsedTime(&elapsed, start, stop);
  cudaEventDestroy(start);
  cudaEventDestroy(stop);
  return elapsed / iterations;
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

  // 1. EngramGather: 32 tokens x 24 rows from an 8-row encoded table.
  constexpr std::uint64_t TOKENS = 32, ROWS = 8;
  std::vector<unsigned char> table(ROWS * 264, 0x38);
  for (std::uint64_t row = 0; row < ROWS; ++row)
    for (std::uint64_t block = 0; block < 8; ++block)
      table[row * 264 + 256 + block] = 127;
  std::vector<std::int64_t> indices(TOKENS * 24);
  for (std::uint64_t token = 0; token < TOKENS; ++token)
    for (std::uint64_t row = 0; row < 24; ++row)
      indices[token * 24 + row] = static_cast<std::int64_t>((token + row) % ROWS);
  std::int64_t* deviceIndices = nullptr;
  unsigned char* deviceTable = nullptr;
  void* deviceGather = nullptr;
  cudaMalloc(&deviceIndices, indices.size() * sizeof(std::int64_t));
  cudaMalloc(&deviceTable, table.size());
  cudaMalloc(&deviceGather, TOKENS * 24 * 256 * sizeof(__nv_bfloat16));
  cudaMemcpy(deviceIndices, indices.data(), indices.size() * sizeof(std::int64_t),
             cudaMemcpyHostToDevice);
  cudaMemcpy(deviceTable, table.data(), table.size(), cudaMemcpyHostToDevice);
  const auto gatherMs = timeMs([&] {
    ndnsf_deepseek_engram_gather_cuda(deviceIndices, deviceTable, deviceGather, TOKENS,
                                      nullptr);
  }, 200);

  // 2. FP8 GEMM M=4 N=64 K=64.
  constexpr std::uint64_t M = 4, N = 64, K = 64;
  std::vector<unsigned char> a(M * K, 0x38), b(K * N, 0x38);
  std::vector<unsigned char> aScales(M * K / 32, 127), bScales(K / 32 * N / 32, 127);
  unsigned char *deviceA = nullptr, *deviceB = nullptr, *deviceAScales = nullptr,
                *deviceBScales = nullptr;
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
  const auto gemmMs = timeMs([&] {
    ndnsf_deepseek_fp8_gemm_cuda(deviceA, deviceB, deviceAScales, deviceBScales,
                                 deviceOut, M, N, K, nullptr);
  }, 200);

  // 3. Decode-shaped FP8/F4 GEMMs: M=4, N=2048, K=2048.
  constexpr std::uint64_t DM = 4, DN = 2048, DK = 2048;
  std::vector<unsigned char> da(DM * DK, 0x38), db8(DK * DN, 0x38);
  std::vector<unsigned char> daScales(DM * DK / 32, 127), db8Scales(DK / 32 * DN / 32, 127);
  unsigned char *dA = nullptr, *dB8 = nullptr, *dAS = nullptr, *dB8S = nullptr;
  float* dOut = nullptr;
  cudaMalloc(&dA, da.size());
  cudaMalloc(&dB8, db8.size());
  cudaMalloc(&dAS, daScales.size());
  cudaMalloc(&dB8S, db8Scales.size());
  cudaMalloc(&dOut, DM * DN * sizeof(float));
  cudaMemcpy(dA, da.data(), da.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(dB8, db8.data(), db8.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(dAS, daScales.data(), daScales.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(dB8S, db8Scales.data(), db8Scales.size(), cudaMemcpyHostToDevice);
  const auto fp8DecodeMs = timeMs([&] {
    ndnsf_deepseek_fp8_gemm_cuda(dA, dB8, dAS, dB8S, dOut, DM, DN, DK, nullptr);
  }, 100);

  std::vector<unsigned char> db4(DK * DN / 2, 0x22);
  std::vector<unsigned char> db4Scales((DK / 32) * DN, 127);
  unsigned char* dB4 = nullptr;
  unsigned char* dB4S = nullptr;
  cudaMalloc(&dB4, db4.size());
  cudaMalloc(&dB4S, db4Scales.size());
  cudaMemcpy(dB4, db4.data(), db4.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(dB4S, db4Scales.data(), db4Scales.size(), cudaMemcpyHostToDevice);
  const auto fp4DecodeMs = timeMs([&] {
    ndnsf_deepseek_fp4_gemm_cuda(dA, dB4, dAS, dB4S, dOut, DM, DN, DK, nullptr);
  }, 100);

  // 4. BF16 rank reduction of 4 partials x 6144 elements.
  constexpr std::uint64_t ELEMENTS = 6144;
  constexpr std::uint32_t RANKS = 4;
  std::vector<void*> buffers;
  std::vector<const void*> pointers;
  for (std::uint32_t rank = 0; rank < RANKS; ++rank) {
    void* buffer = nullptr;
    cudaMalloc(&buffer, ELEMENTS * sizeof(std::uint16_t));
    cudaMemset(buffer, 0, ELEMENTS * sizeof(std::uint16_t));
    buffers.push_back(buffer);
    pointers.push_back(buffer);
  }
  const void** tablePointers = nullptr;
  cudaMalloc(&tablePointers, pointers.size() * sizeof(void*));
  cudaMemcpy(tablePointers, pointers.data(), pointers.size() * sizeof(void*),
             cudaMemcpyHostToDevice);
  void* sumOut = nullptr;
  cudaMalloc(&sumOut, ELEMENTS * sizeof(std::uint16_t));
  const auto reduceMs = timeMs([&] {
    ndnsf_deepseek_bf16_rank_sum_cuda(tablePointers, sumOut, ELEMENTS, RANKS, nullptr);
  }, 200);

  cudaFree(deviceIndices);
  cudaFree(deviceTable);
  cudaFree(deviceGather);
  cudaFree(deviceA);
  cudaFree(deviceB);
  cudaFree(deviceAScales);
  cudaFree(deviceBScales);
  cudaFree(deviceOut);
  cudaFree(dA);
  cudaFree(dB8);
  cudaFree(dAS);
  cudaFree(dB8S);
  cudaFree(dB4);
  cudaFree(dB4S);
  cudaFree(dOut);
  for (auto buffer : buffers) cudaFree(buffer);
  cudaFree(tablePointers);
  cudaFree(sumOut);
  const auto gflops = [] (double ms, double m, double n, double k) {
    return ms > 0 ? (2.0 * m * n * k / 1e9) / (ms / 1e3) : 0.0;
  };
  std::printf("KERNEL_BENCH engram_gather_ms=%.6f fp8_gemm_ms=%.6f bf16_reduce_ms=%.6f "
              "fp8_decode_4x2048x2048_ms=%.6f fp4_decode_4x2048x2048_ms=%.6f "
              "fp8_decode_gflops=%.2f fp4_decode_gflops=%.2f\n",
              gatherMs, gemmMs, reduceMs, fp8DecodeMs, fp4DecodeMs,
              gflops(fp8DecodeMs, 4, 2048, 2048), gflops(fp4DecodeMs, 4, 2048, 2048));
  return 0;
}
