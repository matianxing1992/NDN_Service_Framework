// Spec 273 C15 CUDA probe: FP8 (32x32 shared weight scale) and FP4 (1x32
// per-column weight scale) GEMM kernels checked against the host reference
// semantics used by deepseek-v41-quant.
//
// Build inside the CUDA devel SIF:
//   nvcc -arch=sm_89 -O2 -o quant-gemm-probe quant_gemm_probe.cu
// Run on a GPU node:
//   apptainer exec --nv cuda-devel.sif ./quant-gemm-probe
#include <cuda_runtime.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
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
decodeE2M1(unsigned char nibble)
{
  const float magnitudes[8] = {0.0f, 0.5f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f, 6.0f};
  const bool negative = (nibble & 0x08) != 0;
  const float magnitude = magnitudes[nibble & 0x07];
  return negative ? -magnitude : magnitude;
}

__device__ float
decodeUE8M0(unsigned char value)
{
  return ldexpf(1.0f, static_cast<int>(value) - 127);
}

__device__ unsigned char
nibbleAt(const unsigned char* bytes, std::uint64_t index)
{
  const auto byte = bytes[index / 2];
  return (index % 2 == 0) ? static_cast<unsigned char>(byte & 0x0F)
                          : static_cast<unsigned char>((byte >> 4) & 0x0F);
}

// C15 FP8: A [M,K] E4M3 with per-row K/32 scales; B [K,N] E4M3 whose scale is
// shared by the whole 32x32 K/N tile (index block*columnBlocks + n/32).
__global__ void
fp8GemmKernel(const unsigned char* a, const unsigned char* b,
              const unsigned char* aScales, const unsigned char* bScales,
              float* out, std::uint64_t m, std::uint64_t n, std::uint64_t k)
{
  const auto row = blockIdx.y;
  const auto column = blockIdx.x * blockDim.x + threadIdx.x;
  if (row >= m || column >= n)
    return;
  const std::uint64_t blocks = k / 32;
  const std::uint64_t columnBlocks = n / 32;
  float sum = 0.0f;
  for (std::uint64_t block = 0; block < blocks; ++block) {
    const float aScale = decodeUE8M0(aScales[row * blocks + block]);
    const float bScale = decodeUE8M0(bScales[block * columnBlocks + column / 32]);
    float blockSum = 0.0f;
    for (std::uint64_t offset = 0; offset < 32; ++offset) {
      const auto index = block * 32 + offset;
      blockSum += decodeE4M3(a[row * k + index]) * decodeE4M3(b[index * n + column]);
    }
    sum += blockSum * aScale * bScale;
  }
  out[row * n + column] = sum;
}

// C15 FP4: packed E2M1 A [M,K] and B [K,N]; B scale per (K/32, column) 1x32.
__global__ void
fp4GemmKernel(const unsigned char* a, const unsigned char* b,
              const unsigned char* aScales, const unsigned char* bScales,
              float* out, std::uint64_t m, std::uint64_t n, std::uint64_t k)
{
  const auto row = blockIdx.y;
  const auto column = blockIdx.x * blockDim.x + threadIdx.x;
  if (row >= m || column >= n)
    return;
  const std::uint64_t blocks = k / 32;
  float sum = 0.0f;
  for (std::uint64_t block = 0; block < blocks; ++block) {
    const float aScale = decodeUE8M0(aScales[row * blocks + block]);
    const float bScale = decodeUE8M0(bScales[block * n + column]);
    float blockSum = 0.0f;
    for (std::uint64_t offset = 0; offset < 32; ++offset) {
      const auto index = block * 32 + offset;
      blockSum += decodeE2M1(nibbleAt(a, row * k + index)) *
                  decodeE2M1(nibbleAt(b, index * n + column));
    }
    sum += blockSum * aScale * bScale;
  }
  out[row * n + column] = sum;
}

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

std::vector<float>
hostFP8(const std::vector<unsigned char>& a, const std::vector<unsigned char>& b,
        const std::vector<unsigned char>& aScales,
        const std::vector<unsigned char>& bScales, std::uint64_t m, std::uint64_t n,
        std::uint64_t k)
{
  const std::uint64_t blocks = k / 32;
  const std::uint64_t columnBlocks = n / 32;
  std::vector<float> out(m * n, 0.0f);
  for (std::uint64_t row = 0; row < m; ++row)
    for (std::uint64_t column = 0; column < n; ++column) {
      float sum = 0.0f;
      for (std::uint64_t block = 0; block < blocks; ++block) {
        const float aScale = hostUE8M0(aScales[row * blocks + block]);
        const float bScale = hostUE8M0(bScales[block * columnBlocks + column / 32]);
        float blockSum = 0.0f;
        for (std::uint64_t offset = 0; offset < 32; ++offset) {
          const auto index = block * 32 + offset;
          blockSum += hostE4M3(a[row * k + index]) * hostE4M3(b[index * n + column]);
        }
        sum += blockSum * aScale * bScale;
      }
      out[row * n + column] = sum;
    }
  return out;
}

std::vector<float>
hostFP4(const std::vector<unsigned char>& a, const std::vector<unsigned char>& b,
        const std::vector<unsigned char>& aScales,
        const std::vector<unsigned char>& bScales, std::uint64_t m, std::uint64_t n,
        std::uint64_t k)
{
  const std::uint64_t blocks = k / 32;
  const auto nibble = [] (const std::vector<unsigned char>& bytes, std::uint64_t index) {
    const auto byte = bytes[index / 2];
    return static_cast<unsigned char>((index % 2 == 0) ? (byte & 0x0F) : ((byte >> 4) & 0x0F));
  };
  std::vector<float> out(m * n, 0.0f);
  for (std::uint64_t row = 0; row < m; ++row)
    for (std::uint64_t column = 0; column < n; ++column) {
      float sum = 0.0f;
      for (std::uint64_t block = 0; block < blocks; ++block) {
        const float aScale = hostUE8M0(aScales[row * blocks + block]);
        const float bScale = hostUE8M0(bScales[block * n + column]);
        float blockSum = 0.0f;
        for (std::uint64_t offset = 0; offset < 32; ++offset) {
          const auto index = block * 32 + offset;
          blockSum += hostE2M1(nibble(a, row * k + index)) *
                      hostE2M1(nibble(b, index * n + column));
        }
        sum += blockSum * aScale * bScale;
      }
      out[row * n + column] = sum;
    }
  return out;
}

std::uint8_t nextByte(std::uint32_t& state)
{
  state = state * 1664525u + 1013904223u;
  return static_cast<std::uint8_t>(state >> 24);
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

  constexpr std::uint64_t M = 4;
  constexpr std::uint64_t N = 64;
  constexpr std::uint64_t K = 64;
  std::uint32_t state = 12345;
  std::vector<unsigned char> a(M * K), b(K * N);
  for (auto& value : a) value = nextByte(state);
  for (auto& value : b) value = nextByte(state);
  std::vector<unsigned char> aScales(M * K / 32), bScales((K / 32) * (N / 32));
  for (auto& value : aScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  for (auto& value : bScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);

  float* deviceOut = nullptr;
  cudaMalloc(&deviceOut, M * N * sizeof(float));
  unsigned char* deviceA = nullptr;
  unsigned char* deviceB = nullptr;
  unsigned char* deviceAScales = nullptr;
  unsigned char* deviceBScales = nullptr;
  cudaMalloc(&deviceA, a.size());
  cudaMalloc(&deviceB, b.size());
  cudaMalloc(&deviceAScales, aScales.size());
  // FP4 uses one scale per (K/32, column): size the buffer for the larger layout.
  cudaMalloc(&deviceBScales, (K / 32) * N);
  cudaMemcpy(deviceA, a.data(), a.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceB, b.data(), b.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceAScales, aScales.data(), aScales.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceBScales, bScales.data(), bScales.size(), cudaMemcpyHostToDevice);
  const auto grid = dim3(static_cast<unsigned>((N + 31) / 32), static_cast<unsigned>(M));
  fp8GemmKernel<<<grid, 32>>>(deviceA, deviceB, deviceAScales, deviceBScales, deviceOut,
                              M, N, K);
  auto status = cudaDeviceSynchronize();
  std::vector<float> fp8Out(M * N);
  cudaMemcpy(fp8Out.data(), deviceOut, M * N * sizeof(float), cudaMemcpyDeviceToHost);
  const auto fp8Reference = hostFP8(a, b, aScales, bScales, M, N, K);

  std::vector<unsigned char> packedA(M * K / 2), packedB(K * N / 2);
  for (auto& value : packedA) value = nextByte(state);
  for (auto& value : packedB) value = nextByte(state);
  std::vector<unsigned char> packedAScales(M * K / 32), packedBScales((K / 32) * N);
  for (auto& value : packedAScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  for (auto& value : packedBScales) value = static_cast<unsigned char>(120 + nextByte(state) % 10);
  cudaMemcpy(deviceA, packedA.data(), packedA.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceB, packedB.data(), packedB.size(), cudaMemcpyHostToDevice);
  cudaMemcpy(deviceAScales, packedAScales.data(), packedAScales.size(),
             cudaMemcpyHostToDevice);
  cudaMemcpy(deviceBScales, packedBScales.data(), packedBScales.size(),
             cudaMemcpyHostToDevice);
  fp4GemmKernel<<<grid, 32>>>(deviceA, deviceB, deviceAScales, deviceBScales, deviceOut,
                              M, N, K);
  const auto fp4Status = cudaDeviceSynchronize();
  std::vector<float> fp4Out(M * N);
  cudaMemcpy(fp4Out.data(), deviceOut, M * N * sizeof(float), cudaMemcpyDeviceToHost);
  const auto fp4Reference = hostFP4(packedA, packedB, packedAScales, packedBScales, M, N, K);

  cudaFree(deviceA);
  cudaFree(deviceB);
  cudaFree(deviceAScales);
  cudaFree(deviceBScales);
  cudaFree(deviceOut);
  if (status != cudaSuccess || fp4Status != cudaSuccess) {
    std::fprintf(stderr, "PROBE_LAUNCH_FAILED\n");
    return 1;
  }
  std::size_t fp8Mismatch = 0;
  std::size_t fp4Mismatch = 0;
  for (std::size_t index = 0; index < fp8Out.size(); ++index) {
    const auto tolerance = 1e-3f * (1.0f + std::fabs(fp8Reference[index]));
    if (std::fabs(fp8Out[index] - fp8Reference[index]) > tolerance) ++fp8Mismatch;
    const auto fp4Tolerance = 1e-3f * (1.0f + std::fabs(fp4Reference[index]));
    if (std::fabs(fp4Out[index] - fp4Reference[index]) > fp4Tolerance) ++fp4Mismatch;
  }
  std::printf("QUANT_GEMM_PROBE m=%llu n=%llu k=%llu fp8_mismatch=%zu fp4_mismatch=%zu\n",
              static_cast<unsigned long long>(M), static_cast<unsigned long long>(N),
              static_cast<unsigned long long>(K), fp8Mismatch, fp4Mismatch);
  return (fp8Mismatch == 0 && fp4Mismatch == 0) ? 0 : 1;
}
