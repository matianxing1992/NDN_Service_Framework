#ifndef NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_QUANT_HPP
#define NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_QUANT_HPP

#include <cstdint>
#include <string>
#include <vector>

namespace ndnsf::di::deepseek {

/** Decode one E4M3 FN byte (the official FP8 weight/activation format). */
float decodeFP8E4M3(std::uint8_t value);

/** Decode one E2M1 nibble (two values per byte, low nibble first). */
float decodeFP4E2M1(std::uint8_t nibble);

/** Decode one UE8M0 block scale (exponent only, bias 127). */
float decodeUE8M0(std::uint8_t value);

/** Packed FP4 tensor: two E2M1 values per byte, row-major. */
struct DeepSeekV41FP4Packed
{
  std::vector<std::uint8_t> bytes;
  std::uint64_t rows = 0;
  std::uint64_t columns = 0;
};

/** Reference dequantization of one FP4 block tile (row-major). */
std::vector<float>
decodeFP4Tile(const DeepSeekV41FP4Packed& packed, std::uint64_t rowBegin,
              std::uint64_t rowEnd, std::uint64_t columnBegin, std::uint64_t columnEnd);

/** Reference quantized GEMM for one 32-element K block.
 *
 * A is `[M,K]` FP8 with per-row/block UE8M0 source scales; B is `[K,N]` FP8 with
 * per-block/per-column UE8M0 weight scales. The returned value is the exact
 * float32 reference sum over the whole K, used as the independent oracle for the
 * CUDA kernels (C15/T40b); it is not a fast path.
 */
struct DeepSeekV41QuantizedGemm
{
  /** Row-major FP8 bytes of `[M,K]`. */
  std::vector<std::uint8_t> a;
  /** Row-major FP8 bytes of `[K,N]`. */
  std::vector<std::uint8_t> b;
  /** Block scale of A: one byte per (row, K/32) block. */
  std::vector<std::uint8_t> aScales;
  /** Block scale of B: one byte per (K/32, column) block. */
  std::vector<std::uint8_t> bScales;
  std::uint64_t m = 0;
  std::uint64_t n = 0;
  std::uint64_t k = 0;
};

std::vector<float>
referenceQuantizedGemm(const DeepSeekV41QuantizedGemm& gemm);


/** Reference FP4 GEMM for one 32-element K block (C15 FP4 path).
 *
 * A is `[M,K]` packed E2M1 (two values per byte, row-major), B is `[K,N]`
 * packed E2M1 with packed rows, both with UE8M0 block scales. The reference
 * computes the exact float32 sum per 32-element K block.
 */
struct DeepSeekV41FP4Gemm
{
  /** Row-major packed E2M1 bytes of `[M,K]`. */
  std::vector<std::uint8_t> a;
  /** Row-major packed E2M1 bytes of `[K,N]`. */
  std::vector<std::uint8_t> b;
  /** One UE8M0 byte per (row, K/32) block of A. */
  std::vector<std::uint8_t> aScales;
  /** One UE8M0 byte per (K/32, column) block of B. */
  std::vector<std::uint8_t> bScales;
  std::uint64_t m = 0;
  std::uint64_t n = 0;
  std::uint64_t k = 0;
};

std::vector<float>
referenceFP4Gemm(const DeepSeekV41FP4Gemm& gemm);

/** Choose the UE8M0 scale for dynamic activation quantization.
 *
 * Returns the power-of-two exponent byte such that `448 * scale >= maxAbs`
 * (E4M3 FN maximum magnitude) and `maxAbs` is representable after scaling.
 * Zero/negative or non-finite magnitudes are rejected.
 */
std::uint8_t
nativeUE8M0ScaleForMaxAbs(float maxAbs);


/** One row-major activation tensor after per-32-block FP8 quantization. */
struct DeepSeekV41QuantizedActivation
{
  std::vector<std::uint8_t> bytes;
  /** One UE8M0 scale per (row, column/32) block. */
  std::vector<std::uint8_t> blockScales;
  std::uint64_t rows = 0;
  std::uint64_t columns = 0;
};

/** Reference dynamic activation quantization (C15): clamp to the E4M3 range,
 *  choose a UE8M0 scale per 32-element block using the frozen model's
 *  magnitude floor, and round to nearest-even E4M3 FN. Columns must be a
 *  multiple of 32. */
DeepSeekV41QuantizedActivation
quantizeActivationFP8(const std::vector<float>& values, std::uint64_t rows,
                      std::uint64_t columns);

/** Reference dequantization of a dynamically quantized activation. */
std::vector<float>
dequantizeActivationFP8(const DeepSeekV41QuantizedActivation& activation);

} // namespace ndnsf::di::deepseek

#endif // NDNSF_DI_ADAPTERS_DEEPSEEK_DEEPSEEK_V41_QUANT_HPP
