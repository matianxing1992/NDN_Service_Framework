// Spec273 T40b groundwork: independent CPU reference codecs and quantized GEMM.
//
// The reference is the oracle the CUDA kernels and the frozen full-model
// comparison will be checked against: E4M3/UE8M0 decode, E2M1 packing and a
// block-scaled FP8 GEMM computed exactly per 32-element K block.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-quant.hpp"

#include <boost/test/unit_test.hpp>

#include <cmath>
#include <limits>
#include <cstdint>
#include <vector>

using namespace ndnsf::di::deepseek;

namespace {

constexpr std::uint8_t FP8_ONE = 0x38;   // E4M3 1.0
constexpr std::uint8_t FP8_TWO = 0x40;   // E4M3 2.0
constexpr std::uint8_t SCALE_ONE = 127;  // UE8M0 2^0
constexpr std::uint8_t SCALE_TWO = 128;  // UE8M0 2^1

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273QuantReference)

BOOST_AUTO_TEST_CASE(FP8AndUE8M0DecodeTheFrozenFormats)
{
  BOOST_CHECK_EQUAL(decodeFP8E4M3(0x00), 0.0f);
  BOOST_CHECK_EQUAL(decodeFP8E4M3(FP8_ONE), 1.0f);
  BOOST_CHECK_EQUAL(decodeFP8E4M3(FP8_TWO), 2.0f);
  BOOST_CHECK_EQUAL(decodeFP8E4M3(0xB8), -1.0f);
  BOOST_CHECK_EQUAL(decodeFP8E4M3(0x37), 0.9375f);
  // Exponent zero is subnormal with a 2^-9 LSB.
  BOOST_CHECK_EQUAL(decodeFP8E4M3(0x01), std::ldexp(1.0f, -9));
  BOOST_CHECK(std::isnan(decodeFP8E4M3(0x7F)));

  BOOST_CHECK_EQUAL(decodeUE8M0(SCALE_ONE), 1.0f);
  BOOST_CHECK_EQUAL(decodeUE8M0(SCALE_TWO), 2.0f);
  BOOST_CHECK_EQUAL(decodeUE8M0(126), 0.5f);
  BOOST_CHECK_THROW(decodeUE8M0(0), std::invalid_argument);
  BOOST_CHECK_THROW(decodeUE8M0(0xFF), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(FP4NibblesDecodeAndRejectHighBits)
{
  const std::vector<std::pair<std::uint8_t, float>> cases = {
    {0, 0.0f}, {1, 0.5f}, {2, 1.0f}, {3, 1.5f},
    {4, 2.0f}, {5, 3.0f}, {6, 4.0f}, {7, 6.0f},
    {0x0F, -6.0f}, {0x09, -0.5f}};
  for (const auto& [nibble, expected] : cases)
    BOOST_CHECK_EQUAL(decodeFP4E2M1(nibble), expected);
  BOOST_CHECK_THROW(decodeFP4E2M1(0x1F), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(FP4TileDecodingFollowsThePackedLayout)
{
  DeepSeekV41FP4Packed packed;
  packed.rows = 2;
  packed.columns = 2;
  packed.bytes = {0x21, 0x54};  // row0: 0.5,1.0; row1: 2.0,3.0
  const auto all = decodeFP4Tile(packed, 0, 2, 0, 2);
  BOOST_REQUIRE_EQUAL(all.size(), 4u);
  BOOST_CHECK_EQUAL(all.at(0), 0.5f);
  BOOST_CHECK_EQUAL(all.at(1), 1.0f);
  BOOST_CHECK_EQUAL(all.at(2), 2.0f);
  BOOST_CHECK_EQUAL(all.at(3), 3.0f);
  const auto last = decodeFP4Tile(packed, 1, 2, 1, 2);
  BOOST_REQUIRE_EQUAL(last.size(), 1u);
  BOOST_CHECK_EQUAL(last.at(0), 3.0f);
  BOOST_CHECK_THROW(decodeFP4Tile(packed, 0, 2, 1, 1), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(QuantizedGemmMatchesTheBlockScaledOracle)
{
  DeepSeekV41QuantizedGemm gemm;
  gemm.m = 1;
  gemm.n = 32;
  gemm.k = 64;
  gemm.a.assign(64, FP8_ONE);
  gemm.b.assign(64 * 32, 0x00);
  for (std::uint64_t k = 0; k < 64; ++k) {
    gemm.b[k * 32 + 0] = FP8_ONE;
    gemm.b[k * 32 + 1] = FP8_TWO;
  }
  gemm.aScales.assign(1 * 2, SCALE_ONE);
  // One UE8M0 scale per 32x32 weight tile: the whole N block shares it.
  gemm.bScales.assign(2 * 1, SCALE_ONE);
  const auto out = referenceQuantizedGemm(gemm);
  BOOST_REQUIRE_EQUAL(out.size(), 32u);
  BOOST_CHECK_EQUAL(out.at(0), 64.0f);
  BOOST_CHECK_EQUAL(out.at(1), 128.0f);
  for (std::uint64_t n = 2; n < 32; ++n)
    BOOST_CHECK_EQUAL(out.at(n), 0.0f);

  // A per-block activation scale applies to its 32-element block only.
  gemm.aScales = {SCALE_TWO, SCALE_ONE};
  const auto scaled = referenceQuantizedGemm(gemm);
  BOOST_CHECK_EQUAL(scaled.at(0), 96.0f);
  BOOST_CHECK_EQUAL(scaled.at(1), 192.0f);

  // C15 FP8: one weight scale per 32x32 tile, so a per-column table is invalid.
  auto perColumnFp8 = gemm;
  perColumnFp8.bScales.assign(2 * 32, SCALE_ONE);
  BOOST_CHECK_THROW(referenceQuantizedGemm(perColumnFp8), std::invalid_argument);
  // The shared tile scale multiplies every column of the tile.
  auto sharedTile = gemm;
  sharedTile.aScales = {SCALE_ONE, SCALE_ONE};
  sharedTile.bScales = {SCALE_TWO, SCALE_TWO};
  const auto sharedOut = referenceQuantizedGemm(sharedTile);
  BOOST_CHECK_EQUAL(sharedOut.at(0), 128.0f);
  BOOST_CHECK_EQUAL(sharedOut.at(1), 256.0f);

  // A non-finite weight scale is rejected by the UE8M0 range check.
  auto infiniteScale = gemm;
  infiniteScale.bScales.assign(2, 0xFF);
  BOOST_CHECK_THROW(referenceQuantizedGemm(infiniteScale), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(MisalignedOrIncompleteGemmInputsAreRejected)
{
  DeepSeekV41QuantizedGemm gemm;
  gemm.m = 1;
  gemm.n = 32;
  gemm.k = 48;
  gemm.a.assign(48, FP8_ONE);
  gemm.b.assign(48 * 32, 0x00);
  gemm.aScales.assign(2, SCALE_ONE);
  gemm.bScales.assign(2 * 1, SCALE_ONE);
  BOOST_CHECK_THROW(referenceQuantizedGemm(gemm), std::invalid_argument);

  gemm.k = 64;
  gemm.a.assign(64, FP8_ONE);
  gemm.b.assign(64 * 32, 0x00);
  gemm.aScales.assign(2, SCALE_ONE);
  gemm.bScales.assign(2, SCALE_ONE);
  auto wrongScales = gemm;
  wrongScales.aScales.assign(1, SCALE_ONE);
  BOOST_CHECK_THROW(referenceQuantizedGemm(wrongScales), std::invalid_argument);
  auto zeroScale = gemm;
  zeroScale.bScales.assign(2, 0);
  BOOST_CHECK_THROW(referenceQuantizedGemm(zeroScale), std::invalid_argument);
  auto narrow = gemm;
  narrow.n = 2;
  narrow.b.assign(64 * 2, 0x00);
  BOOST_CHECK_THROW(referenceQuantizedGemm(narrow), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(FP4GemmMatchesTheBlockScaledOracle)
{
  DeepSeekV41FP4Gemm gemm;
  gemm.m = 1;
  gemm.n = 32;
  gemm.k = 64;
  gemm.a.assign(32, 0x22);   // all 1.0
  // Row-major packed [K,32]: packed columns 0/1 carry 1.0/2.0, the rest zero.
  gemm.b.assign(64 * 16, 0x00);
  for (std::uint64_t k = 0; k < 64; ++k)
    gemm.b[k * 16] = 0x42;   // low nibble 2 -> 1.0, high nibble 4 -> 2.0
  gemm.aScales.assign(1 * 2, SCALE_ONE);
  // C15 FP4: one weight scale per output column and K block.
  gemm.bScales.assign(2 * 32, SCALE_ONE);
  const auto out = referenceFP4Gemm(gemm);
  BOOST_REQUIRE_EQUAL(out.size(), 32u);
  BOOST_CHECK_EQUAL(out.at(0), 64.0f);
  BOOST_CHECK_EQUAL(out.at(1), 128.0f);
  for (std::uint64_t n = 2; n < 32; ++n)
    BOOST_CHECK_EQUAL(out.at(n), 0.0f);

  gemm.aScales = {SCALE_TWO, SCALE_ONE};
  const auto scaled = referenceFP4Gemm(gemm);
  BOOST_CHECK_EQUAL(scaled.at(0), 96.0f);
  BOOST_CHECK_EQUAL(scaled.at(1), 192.0f);

  auto misaligned = gemm;
  misaligned.k = 48;
  misaligned.a.assign(24, 0x22);
  misaligned.b.assign(48 * 16, 0x00);
  misaligned.aScales.assign(2, SCALE_ONE);
  misaligned.bScales.assign(2 * 1, SCALE_ONE);
  BOOST_CHECK_THROW(referenceFP4Gemm(misaligned), std::invalid_argument);
  auto oddColumns = gemm;
  oddColumns.n = 16;
  oddColumns.b.assign(64 * 8, 0x00);
  BOOST_CHECK_THROW(referenceFP4Gemm(oddColumns), std::invalid_argument);
  auto wrongScales = gemm;
  wrongScales.bScales.assign(1, SCALE_ONE);
  BOOST_CHECK_THROW(referenceFP4Gemm(wrongScales), std::invalid_argument);
  // The FP4 scale is per column: two columns with identical packed weights but
  // different column scales must produce different contributions.
  DeepSeekV41FP4Gemm columns;
  columns.m = 1;
  columns.n = 2;
  columns.k = 64;
  columns.a.assign(32, 0x22);   // all 1.0
  columns.b.assign(64, 0x22);   // each row: both columns are 1.0
  columns.aScales.assign(2, SCALE_ONE);
  columns.bScales.assign(2 * 2, SCALE_ONE);
  columns.bScales.at(0 * 2 + 1) = SCALE_TWO;  // block 0, column 1
  columns.bScales.at(1 * 2 + 1) = SCALE_TWO;  // block 1, column 1
  const auto perColumn = referenceFP4Gemm(columns);
  BOOST_CHECK_EQUAL(perColumn.at(0), 64.0f);
  BOOST_CHECK_EQUAL(perColumn.at(1), 128.0f);
}

BOOST_AUTO_TEST_CASE(DynamicActivationScaleCoversTheE4M3Range)
{
  for (const float magnitude : {1.0f, 448.0f, 1000.0f, 0.001f}) {
    const auto scale = nativeUE8M0ScaleForMaxAbs(magnitude);
    const auto decoded = decodeUE8M0(scale);
    BOOST_CHECK_GE(448.0f * decoded, magnitude);
    // The next smaller power of two would not cover the magnitude.
    BOOST_CHECK_LT(448.0f * decoded * 0.5f, magnitude);
  }
  BOOST_CHECK_EQUAL(nativeUE8M0ScaleForMaxAbs(448.0f), 127);
  BOOST_CHECK_EQUAL(nativeUE8M0ScaleForMaxAbs(1.0f), 119);
  BOOST_CHECK_THROW(nativeUE8M0ScaleForMaxAbs(0.0f), std::invalid_argument);
  BOOST_CHECK_THROW(nativeUE8M0ScaleForMaxAbs(-1.0f), std::invalid_argument);
  BOOST_CHECK_THROW(nativeUE8M0ScaleForMaxAbs(std::numeric_limits<float>::infinity()),
                    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(DynamicActivationQuantizationIsBlockLocal)
{
  // Block 0 holds exactly 1.0; block 1 holds a large magnitude.
  std::vector<float> values(32, 1.0f);
  values.insert(values.end(), 32, 1000.0f);
  const auto quantized = quantizeActivationFP8(values, 1, 64);
  BOOST_REQUIRE_EQUAL(quantized.bytes.size(), 64u);
  BOOST_REQUIRE_EQUAL(quantized.blockScales.size(), 2u);
  // Each 32-element block chooses its own scale; the small block is unaffected
  // by the large block next to it.
  BOOST_CHECK_EQUAL(quantized.blockScales.at(0), nativeUE8M0ScaleForMaxAbs(1.0f));
  BOOST_CHECK_EQUAL(quantized.blockScales.at(1), nativeUE8M0ScaleForMaxAbs(1000.0f));
  const auto decoded = dequantizeActivationFP8(quantized);
  BOOST_REQUIRE_EQUAL(decoded.size(), 64u);
  for (std::uint64_t index = 0; index < 32; ++index) {
    BOOST_CHECK(std::abs(decoded.at(index) - 1.0f) <= 1e-6f);
  }
  for (std::uint64_t index = 32; index < 64; ++index) {
    // E4M3 has three mantissa bits: round-to-nearest stays within 1/16 relative.
    BOOST_CHECK(std::abs(decoded.at(index) - 1000.0f) <= 1000.0f / 16.0f);
  }

  // A zero block still has a valid scale and round-trips exactly.
  const auto zeros = quantizeActivationFP8(std::vector<float>(32, 0.0f), 1, 32);
  BOOST_CHECK_EQUAL(zeros.blockScales.at(0), 105u); // ceil(log2(1e-4 / 448)) + 127
  const auto zeroDecoded = dequantizeActivationFP8(zeros);
  for (const auto value : zeroDecoded)
    BOOST_CHECK_EQUAL(value, 0.0f);

  BOOST_CHECK_THROW(quantizeActivationFP8(std::vector<float>(33, 1.0f), 1, 33),
                    std::invalid_argument);
  BOOST_CHECK_THROW(quantizeActivationFP8(std::vector<float>(31, 1.0f), 1, 32),
                    std::invalid_argument);
  {
    std::vector<float> withNaN(32, 1.0f);
    withNaN.back() = std::numeric_limits<float>::quiet_NaN();
    BOOST_CHECK_THROW(quantizeActivationFP8(withNaN, 1, 32), std::invalid_argument);
  }
  auto broken = quantized;
  broken.blockScales.pop_back();
  BOOST_CHECK_THROW(dequantizeActivationFP8(broken), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(DynamicActivationMatchesFrozenMagnitudeFloorAndTies)
{
  std::vector<float> values(64, 1.0e-5f);
  values.at(32) = 448.0f;
  values.at(33) = 1.1875f;
  values.at(34) = -1.1875f;
  const auto result = quantizeActivationFP8(values, 1, 64);
  BOOST_REQUIRE_EQUAL(result.blockScales.size(), 2u);
  BOOST_CHECK_EQUAL(result.blockScales.at(0), 105u);
  BOOST_CHECK_EQUAL(result.blockScales.at(1), 127u);
  // The midpoint between 1.125 (0x39) and 1.25 (0x3A) rounds to 0x3A.
  BOOST_CHECK_EQUAL(result.bytes.at(33), 0x3Au);
  BOOST_CHECK_EQUAL(result.bytes.at(34), 0xBAu);
}

BOOST_AUTO_TEST_SUITE_END()
