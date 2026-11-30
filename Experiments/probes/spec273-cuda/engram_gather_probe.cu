// Spec 273 C13 CUDA probe: EngramGather row gather + E4M3/UE8M0 decode.
//
// Self-contained experiment probe (not product code yet). Build inside a CUDA
// devel container and run on a GPU node:
//   nvcc -arch=sm_89 -O2 -o engram-gather-probe engram_gather_probe.cu
//   apptainer exec --nv cuda-devel.sif ./engram-gather-probe
#include <cuda_bf16.h>
#include <cuda_runtime.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

__device__ float
decodeE4M3(unsigned char value)
{
  const bool negative = (value & 0x80) != 0;
  const unsigned exponent = (value >> 3) & 0x0F;
  const unsigned mantissa = value & 0x07;
  if (exponent == 0)
    return (negative ? -1.0f : 1.0f) * ldexpf(static_cast<float>(mantissa), -9);
  if (exponent == 0x0F && mantissa == 0x07)
    return nanf("");
  return (negative ? -1.0f : 1.0f) *
    ldexpf(1.0f + static_cast<float>(mantissa) / 8.0f,
           static_cast<int>(exponent) - 7);
}

__device__ float
decodeUE8M0(unsigned char value)
{
  return ldexpf(1.0f, static_cast<int>(value) - 127);
}

// One thread gathers one (token, row) pair: 256 E4M3 values scaled by 8 UE8M0
// block scales (32 values per scale), emitted as 256 bf16 values.
__global__ void
engramGatherKernel(const std::int64_t* indices, const unsigned char* table,
                   __nv_bfloat16* output, std::int64_t tokens)
{
  const std::int64_t token = blockIdx.x;
  const std::int64_t row = threadIdx.x;
  if (token >= tokens || row >= 24)
    return;
  const std::int64_t tableRow = indices[token * 24 + row];
  const unsigned char* encoded = table + tableRow * 264;
  __nv_bfloat16* out = output + (token * 24 + row) * 256;
  for (std::int64_t block = 0; block < 8; ++block) {
    const float scale = decodeUE8M0(encoded[256 + block]);
    for (std::int64_t offset = 0; offset < 32; ++offset) {
      const auto value = static_cast<std::int64_t>(block * 32 + offset);
      out[value] = __float2bfloat16(decodeE4M3(encoded[value]) * scale);
    }
  }
}

float
hostDecodeE4M3(unsigned char value)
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

std::vector<float>
hostReference(const std::vector<std::int64_t>& indices,
              const std::vector<unsigned char>& table, std::int64_t tokenCount)
{
  std::vector<float> expected(static_cast<std::size_t>(tokenCount) * 24 * 256);
  for (std::int64_t token = 0; token < tokenCount; ++token) {
    for (std::int64_t row = 0; row < 24; ++row) {
      const auto tableRow = indices[static_cast<std::size_t>(token * 24 + row)];
      const auto* encoded = table.data() + tableRow * 264;
      for (std::int64_t block = 0; block < 8; ++block) {
        const float scale = std::ldexp(1.0f, static_cast<int>(encoded[256 + block]) - 127);
        for (std::int64_t offset = 0; offset < 32; ++offset) {
          const auto index = static_cast<std::size_t>(block * 32 + offset);
          expected[static_cast<std::size_t>((token * 24 + row) * 256 + index)] =
            hostDecodeE4M3(encoded[index]) * scale;
        }
      }
    }
  }
  return expected;
}

} // namespace

int
main()
{
  int deviceCount = 0;
  if (cudaGetDeviceCount(&deviceCount) != cudaSuccess || deviceCount == 0) {
    std::fprintf(stderr, "PROBE_CUDA_UNAVAILABLE\n");
    return 2;
  }
  cudaDeviceProp properties{};
  cudaGetDeviceProperties(&properties, 0);
  std::printf("DEVICE %s sm_%d%d\n", properties.name, properties.major,
              properties.minor);

  constexpr std::int64_t ROWS = 8;
  constexpr std::int64_t TOKENS = 32;
  std::vector<unsigned char> table(static_cast<std::size_t>(ROWS) * 264);
  for (std::int64_t row = 0; row < ROWS; ++row) {
    for (std::int64_t index = 0; index < 256; ++index)
      table[static_cast<std::size_t>(row * 264 + index)] =
        static_cast<unsigned char>(0x38);  // E4M3 value 1.0
    for (std::int64_t block = 0; block < 8; ++block)
      table[static_cast<std::size_t>(row * 264 + 256 + block)] =
        static_cast<unsigned char>(127 + (row % 3) * 2 - 2);  // scale 2^-2..2^2
  }
  std::vector<std::int64_t> indices(static_cast<std::size_t>(TOKENS) * 24);
  for (std::int64_t token = 0; token < TOKENS; ++token)
    for (std::int64_t row = 0; row < 24; ++row)
      indices[static_cast<std::size_t>(token * 24 + row)] = (token + row) % ROWS;

  std::int64_t* deviceIndices = nullptr;
  unsigned char* deviceTable = nullptr;
  __nv_bfloat16* deviceOutput = nullptr;
  cudaMalloc(&deviceIndices, indices.size() * sizeof(std::int64_t));
  cudaMalloc(&deviceTable, table.size());
  cudaMalloc(&deviceOutput, static_cast<std::size_t>(TOKENS) * 24 * 256 *
                              sizeof(__nv_bfloat16));
  cudaMemcpy(deviceIndices, indices.data(), indices.size() * sizeof(std::int64_t),
             cudaMemcpyHostToDevice);
  cudaMemcpy(deviceTable, table.data(), table.size(), cudaMemcpyHostToDevice);
  engramGatherKernel<<<static_cast<unsigned>(TOKENS), 32>>>(
    deviceIndices, deviceTable, deviceOutput, TOKENS);
  const auto launch = cudaDeviceSynchronize();
  if (launch != cudaSuccess) {
    std::fprintf(stderr, "PROBE_LAUNCH_FAILED %s\n", cudaGetErrorString(launch));
    return 1;
  }
  std::vector<__nv_bfloat16> output(static_cast<std::size_t>(TOKENS) * 24 * 256);
  cudaMemcpy(output.data(), deviceOutput, output.size() * sizeof(__nv_bfloat16),
             cudaMemcpyDeviceToHost);
  cudaFree(deviceIndices);
  cudaFree(deviceTable);
  cudaFree(deviceOutput);

  const auto expected = hostReference(indices, table, TOKENS);
  std::size_t mismatches = 0;
  for (std::size_t index = 0; index < output.size(); ++index) {
    const auto actual = __bfloat162float(output[index]);
    if (std::fabs(actual - expected[index]) > 1e-3f) ++mismatches;
  }
  std::printf("ENGRAM_GATHER_PROBE tokens=%lld values=%zu mismatches=%zu rows=%lld\n",
              static_cast<long long>(TOKENS), output.size(), mismatches,
              static_cast<long long>(ROWS));
  return mismatches == 0 ? 0 : 1;
}
