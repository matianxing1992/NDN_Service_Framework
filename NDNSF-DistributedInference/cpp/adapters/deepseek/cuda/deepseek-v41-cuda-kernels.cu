// Spec 273 C13/C15 CUDA kernels.
//
// Stream-aware launch helpers with a plain C ABI so an ONNX Runtime custom-op
// wrapper (domain `ndnsf.deepseek`) can call them without exposing CUDA types in
// the adapter interface. Build with the CUDA devel toolkit:
//
//   nvcc -arch=sm_89 -O2 -c deepseek-v41-cuda-kernels.cu
//
// The host references live in deepseek-v41-quant/engram; numerical parity is
// checked by the experiment probes under Experiments/probes/spec273-cuda.
#include <cuda_bf16.h>
#include <cuda_runtime.h>

#include <cstdint>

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

// C13: 24 rows per token, each row 256 E4M3 values + 8 UE8M0 block scales.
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

// C15 FP8: B scale shared by the whole 32x32 K/N tile.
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

// C15 FP4: B scale is 1x32 per output column and K block.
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

// C12: BF16 rank reduction without a host floating-point fallback. Each output
// element is the exact float sum of the ranks' bf16 contributions, emitted as
// bf16; the partial count is bounded so the pointer table stays bounded too.
__global__ void
bf16RankSumKernel(const __nv_bfloat16* const* partials, __nv_bfloat16* output,
                  std::uint64_t elements, std::uint32_t ranks)
{
  const auto index = blockIdx.x * blockDim.x + threadIdx.x;
  if (index >= elements)
    return;
  float sum = 0.0f;
  for (std::uint32_t rank = 0; rank < ranks; ++rank)
    sum += __bfloat162float(partials[rank][index]);
  output[index] = __float2bfloat16(sum);
}

} // namespace

extern "C" {

cudaError_t
ndnsf_deepseek_engram_gather_cuda(const std::int64_t* indices,
                                  const unsigned char* table,
                                  void* output, std::uint64_t tokens,
                                  cudaStream_t stream)
{
  if (indices == nullptr || table == nullptr || output == nullptr || tokens == 0)
    return cudaErrorInvalidValue;
  engramGatherKernel<<<static_cast<unsigned>(tokens), 32, 0, stream>>>(
    indices, table, static_cast<__nv_bfloat16*>(output),
    static_cast<std::int64_t>(tokens));
  return cudaGetLastError();
}

cudaError_t
ndnsf_deepseek_fp8_gemm_cuda(const unsigned char* a, const unsigned char* b,
                             const unsigned char* aScales, const unsigned char* bScales,
                             float* out, std::uint64_t m, std::uint64_t n,
                             std::uint64_t k, cudaStream_t stream)
{
  if (a == nullptr || b == nullptr || aScales == nullptr || bScales == nullptr ||
      out == nullptr || m == 0 || n == 0 || k == 0 || k % 32 != 0 || n % 32 != 0)
    return cudaErrorInvalidValue;
  const auto grid = dim3(static_cast<unsigned>((n + 31) / 32), static_cast<unsigned>(m));
  fp8GemmKernel<<<grid, 32, 0, stream>>>(a, b, aScales, bScales, out, m, n, k);
  return cudaGetLastError();
}

cudaError_t
ndnsf_deepseek_bf16_rank_sum_cuda(const void* const* partials, void* output,
                                  std::uint64_t elements, std::uint32_t ranks,
                                  cudaStream_t stream)
{
  if (partials == nullptr || output == nullptr || elements == 0 ||
      ranks == 0 || ranks > 8)
    return cudaErrorInvalidValue;
  const auto threads = 256;
  const auto blocks = static_cast<unsigned>((elements + threads - 1) / threads);
  bf16RankSumKernel<<<blocks, threads, 0, stream>>>(
    reinterpret_cast<const __nv_bfloat16* const*>(partials),
    static_cast<__nv_bfloat16*>(output), elements, ranks);
  return cudaGetLastError();
}

cudaError_t
ndnsf_deepseek_fp4_gemm_cuda(const unsigned char* a, const unsigned char* b,
                             const unsigned char* aScales, const unsigned char* bScales,
                             float* out, std::uint64_t m, std::uint64_t n,
                             std::uint64_t k, cudaStream_t stream)
{
  if (a == nullptr || b == nullptr || aScales == nullptr || bScales == nullptr ||
      out == nullptr || m == 0 || n == 0 || k == 0 || k % 32 != 0 || n % 2 != 0)
    return cudaErrorInvalidValue;
  const auto grid = dim3(static_cast<unsigned>((n + 31) / 32), static_cast<unsigned>(m));
  fp4GemmKernel<<<grid, 32, 0, stream>>>(a, b, aScales, bScales, out, m, n, k);
  return cudaGetLastError();
}

} // extern "C"
