#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-quant.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace ndnsf::di::deepseek {
namespace {

void
require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::invalid_argument("deepseek v41 quant reference: " + message);
}

// Standard E4M3 FN decode table: exponent 0 is subnormal, the all-ones
// exponent/mantissa pattern is NaN (E4M3 FN has no infinity).
float
decodeE4M3Table(std::uint8_t value)
{
  const bool negative = (value & 0x80) != 0;
  const std::uint8_t exponent = (value >> 3) & 0x0F;
  const std::uint8_t mantissa = value & 0x07;
  if (exponent == 0)
    return (negative ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(mantissa), -9);
  if (exponent == 0x0F && mantissa == 0x07)
    return std::nanf("");
  return (negative ? -1.0f : 1.0f) *
    std::ldexp(1.0f + static_cast<float>(mantissa) / 8.0f,
               static_cast<int>(exponent) - 7);
}

// Standard E2M1 decode: subnormal 0.5 step, then 1/1.5/2/3/4/6.
float
decodeE2M1Table(std::uint8_t nibble)
{
  static const float magnitudes[8] = {0.0f, 0.5f, 1.0f, 1.5f, 2.0f, 3.0f, 4.0f, 6.0f};
  const bool negative = (nibble & 0x08) != 0;
  const float magnitude = magnitudes[nibble & 0x07];
  return negative ? -magnitude : magnitude;
}

} // namespace

float
decodeFP8E4M3(std::uint8_t value)
{
  return decodeE4M3Table(value);
}

float
decodeFP4E2M1(std::uint8_t nibble)
{
  require((nibble & 0xF0) == 0, "FP4 nibble has bits outside the low nibble");
  return decodeE2M1Table(nibble);
}

float
decodeUE8M0(std::uint8_t value)
{
  // 0x00 has no defined exponent and 0xFF decodes to +inf (2^128): both are
  // outside the finite UE8M0 code range and must never enter a reference path.
  require(value != 0 && value != 0xFF,
          "UE8M0 value is reserved (zero or non-finite)");
  return std::ldexp(1.0f, static_cast<int>(value) - 127);
}

std::vector<float>
decodeFP4Tile(const DeepSeekV41FP4Packed& packed, std::uint64_t rowBegin,
              std::uint64_t rowEnd, std::uint64_t columnBegin,
              std::uint64_t columnEnd)
{
  require(packed.rows > 0 && packed.columns > 0, "packed tile has an empty shape");
  require(packed.columns % 2 == 0, "packed FP4 columns must be even");
  require(rowBegin < rowEnd && rowEnd <= packed.rows, "row range is invalid");
  require(columnBegin < columnEnd && columnEnd <= packed.columns,
          "column range is invalid");
  require(packed.bytes.size() == packed.rows * packed.columns / 2,
          "packed byte size differs from the shape");
  const auto rowBytes = packed.columns / 2;
  std::vector<float> result;
  result.reserve((rowEnd - rowBegin) * (columnEnd - columnBegin));
  for (std::uint64_t row = rowBegin; row < rowEnd; ++row) {
    const auto* source = packed.bytes.data() + row * rowBytes;
    for (std::uint64_t column = columnBegin; column < columnEnd; ++column) {
      const auto byte = source[column / 2];
      const auto nibble = (column % 2 == 0) ? byte & 0x0F : (byte >> 4) & 0x0F;
      result.push_back(decodeE2M1Table(nibble));
    }
  }
  return result;
}

std::vector<float>
referenceQuantizedGemm(const DeepSeekV41QuantizedGemm& gemm)
{
  constexpr std::uint64_t kBlock = 32;
  require(gemm.m > 0 && gemm.n > 0 && gemm.k > 0, "GEMM shape is empty");
  require(gemm.k % kBlock == 0, "GEMM K must be a multiple of the 32-element block");
  require(gemm.n % kBlock == 0, "GEMM N must be a multiple of the 32-column weight tile");
  const auto blocks = gemm.k / kBlock;
  const auto columnBlocks = gemm.n / kBlock;
  require(gemm.a.size() == gemm.m * gemm.k, "A byte size differs from [M,K]");
  require(gemm.b.size() == gemm.k * gemm.n, "B byte size differs from [K,N]");
  require(gemm.aScales.size() == gemm.m * blocks, "A scale count differs from [M,K/32]");
  require(gemm.bScales.size() == blocks * columnBlocks,
          "B scale count differs from [K/32,N/32]");
  std::vector<float> out(gemm.m * gemm.n, 0.0f);
  for (std::uint64_t m = 0; m < gemm.m; ++m) {
    for (std::uint64_t n = 0; n < gemm.n; ++n) {
      float sum = 0.0f;
      for (std::uint64_t block = 0; block < blocks; ++block) {
        const auto aScale = decodeUE8M0(gemm.aScales[m * blocks + block]);
        // C15: the weight scale is shared by the whole 32x32 K/N tile.
        const auto bScale = decodeUE8M0(
          gemm.bScales[block * columnBlocks + n / kBlock]);
        float blockSum = 0.0f;
        for (std::uint64_t offset = 0; offset < kBlock; ++offset) {
          const auto k = block * kBlock + offset;
          blockSum += decodeE4M3Table(gemm.a[m * gemm.k + k]) *
                      decodeE4M3Table(gemm.b[k * gemm.n + n]);
        }
        sum += blockSum * aScale * bScale;
      }
      out[m * gemm.n + n] = sum;
    }
  }
  return out;
}


std::vector<float>
referenceFP4Gemm(const DeepSeekV41FP4Gemm& gemm)
{
  constexpr std::uint64_t kBlock = 32;
  require(gemm.m > 0 && gemm.n > 0 && gemm.k > 0, "FP4 GEMM shape is empty");
  require(gemm.k % kBlock == 0, "FP4 GEMM K must be a multiple of 32");
  require(gemm.a.size() == gemm.m * gemm.k / 2,
          "FP4 A byte size differs from packed [M,K]");
  require(gemm.n % 2 == 0, "FP4 B column count must be even for packed rows");
  require(gemm.b.size() == gemm.k * gemm.n / 2,
          "FP4 B byte size differs from packed [K,N]");
  const auto blocks = gemm.k / kBlock;
  require(gemm.aScales.size() == gemm.m * blocks, "FP4 A scale count differs");
  // C15: the FP4 weight scale is per output column and K block (1x32).
  require(gemm.bScales.size() == blocks * gemm.n,
          "FP4 B scale count differs from [K/32,N]");
  const auto nibbleAt = [] (const std::vector<std::uint8_t>& bytes, std::uint64_t index) {
    const auto byte = bytes.at(index / 2);
    return (index % 2 == 0) ? static_cast<std::uint8_t>(byte & 0x0F)
                            : static_cast<std::uint8_t>((byte >> 4) & 0x0F);
  };
  std::vector<float> out(gemm.m * gemm.n, 0.0f);
  for (std::uint64_t m = 0; m < gemm.m; ++m) {
    for (std::uint64_t n = 0; n < gemm.n; ++n) {
      float sum = 0.0f;
      for (std::uint64_t block = 0; block < blocks; ++block) {
        const auto aScale = decodeUE8M0(gemm.aScales.at(m * blocks + block));
        const auto bScale = decodeUE8M0(gemm.bScales.at(block * gemm.n + n));
        float blockSum = 0.0f;
        for (std::uint64_t offset = 0; offset < kBlock; ++offset) {
          const auto k = block * kBlock + offset;
          blockSum += decodeE2M1Table(nibbleAt(gemm.a, m * gemm.k + k)) *
                      decodeE2M1Table(nibbleAt(gemm.b, k * gemm.n + n));
        }
        sum += blockSum * aScale * bScale;
      }
      out[m * gemm.n + n] = sum;
    }
  }
  return out;
}

std::uint8_t
nativeUE8M0ScaleForMaxAbs(float maxAbs)
{
  require(std::isfinite(maxAbs) && maxAbs > 0.0f,
          "activation magnitude must be finite and positive");
  constexpr float E4M3_MAX_INV = 1.0f / 448.0f;
  int exponent = 0;
  const auto fraction = std::frexp(maxAbs * E4M3_MAX_INV, &exponent);
  require(fraction > 0.0f, "activation magnitude underflows the UE8M0 range");
  const auto biased = exponent + 127 - (fraction == 0.5f);
  require(biased >= 1 && biased <= 254, "activation magnitude is outside the UE8M0 range");
  return static_cast<std::uint8_t>(biased);
}


namespace {

std::uint8_t
encodeE4M3Nearest(float value)
{
  // Search the positive finite codes and use the even code at a midpoint.
  const auto clamped = std::min(448.0f, std::abs(value));
  std::uint8_t best = 0x00;
  float bestDistance = std::abs(clamped);
  for (std::uint32_t code = 1; code <= 0x7E; ++code) {
    const auto candidate = decodeE4M3Table(static_cast<std::uint8_t>(code));
    const auto distance = std::abs(candidate - clamped);
    if (distance < bestDistance || (distance == bestDistance && (code & 1) == 0)) {
      bestDistance = distance;
      best = static_cast<std::uint8_t>(code);
    }
  }
  return static_cast<std::uint8_t>(best | (std::signbit(value) ? 0x80 : 0));
}

} // namespace

DeepSeekV41QuantizedActivation
quantizeActivationFP8(const std::vector<float>& values, std::uint64_t rows,
                      std::uint64_t columns)
{
  constexpr std::uint64_t block = 32;
  require(rows > 0 && columns > 0, "activation shape is empty");
  require(columns % block == 0, "activation columns must be a multiple of 32");
  require(rows <= std::numeric_limits<std::uint64_t>::max() / columns &&
          values.size() == rows * columns, "activation size differs from [rows, columns]");
  const auto blocks = columns / block;
  DeepSeekV41QuantizedActivation result;
  result.rows = rows;
  result.columns = columns;
  result.bytes.resize(values.size());
  result.blockScales.resize(rows * blocks);
  for (std::uint64_t row = 0; row < rows; ++row) {
    for (std::uint64_t columnBlock = 0; columnBlock < blocks; ++columnBlock) {
      float maxAbs = 0.0f;
      for (std::uint64_t offset = 0; offset < block; ++offset) {
        const auto value = values.at(row * columns + columnBlock * block + offset);
        require(std::isfinite(value), "activation value is not finite");
        maxAbs = std::max(maxAbs, std::abs(value));
      }
      const auto scale = nativeUE8M0ScaleForMaxAbs(std::max(maxAbs, 1.0e-4f));
      result.blockScales.at(row * blocks + columnBlock) = scale;
      const auto decodedScale = decodeUE8M0(scale);
      for (std::uint64_t offset = 0; offset < block; ++offset) {
        const auto index = row * columns + columnBlock * block + offset;
        result.bytes.at(index) = encodeE4M3Nearest(values.at(index) / decodedScale);
      }
    }
  }
  return result;
}

std::vector<float>
dequantizeActivationFP8(const DeepSeekV41QuantizedActivation& activation)
{
  constexpr std::uint64_t block = 32;
  require(activation.rows > 0 && activation.columns > 0, "activation shape is empty");
  require(activation.columns % block == 0, "activation columns must be a multiple of 32");
  require(activation.rows <= std::numeric_limits<std::uint64_t>::max() / activation.columns &&
          activation.bytes.size() == activation.rows * activation.columns,
          "activation byte count differs from the shape");
  const auto blocks = activation.columns / block;
  require(activation.blockScales.size() == activation.rows * blocks,
          "activation scale count differs from [rows, columns/32]");
  std::vector<float> result(activation.bytes.size(), 0.0f);
  for (std::uint64_t row = 0; row < activation.rows; ++row) {
    for (std::uint64_t columnBlock = 0; columnBlock < blocks; ++columnBlock) {
      const auto scale = decodeUE8M0(activation.blockScales.at(row * blocks + columnBlock));
      for (std::uint64_t offset = 0; offset < block; ++offset) {
        const auto index = row * activation.columns + columnBlock * block + offset;
        result.at(index) = decodeE4M3Table(activation.bytes.at(index)) * scale;
      }
    }
  }
  return result;
}

} // namespace ndnsf::di::deepseek
