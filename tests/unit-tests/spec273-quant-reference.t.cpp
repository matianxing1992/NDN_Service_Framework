// Spec273 T40b groundwork: independent CPU reference codecs and quantized GEMM.
//
// The reference is the oracle the CUDA kernels and the frozen full-model
// comparison will be checked against: E4M3/UE8M0 decode, E2M1 packing and a
// block-scaled FP8 GEMM computed exactly per 32-element K block.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-quant.hpp"

#include <boost/test/unit_test.hpp>

#include <cmath>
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
  gemm.n = 2;
  gemm.k = 64;
  gemm.a.assign(64, FP8_ONE);
  gemm.b.assign(64 * 2, FP8_ONE);
  for (std::uint64_t k = 0; k < 64; ++k)
    gemm.b[k * 2 + 1] = FP8_TWO;
  gemm.aScales.assign(1 * 2, SCALE_ONE);
  gemm.bScales.assign(2 * 2, SCALE_ONE);
  const auto out = referenceQuantizedGemm(gemm);
  BOOST_REQUIRE_EQUAL(out.size(), 2u);
  BOOST_CHECK_EQUAL(out.at(0), 64.0f);
  BOOST_CHECK_EQUAL(out.at(1), 128.0f);

  // A per-block activation scale applies to its 32-element block only.
  gemm.aScales = {SCALE_TWO, SCALE_ONE};
  const auto scaled = referenceQuantizedGemm(gemm);
  BOOST_REQUIRE_EQUAL(scaled.size(), 2u);
  BOOST_CHECK_EQUAL(scaled.at(0), 96.0f);   // 32*2 + 32*1
  BOOST_CHECK_EQUAL(scaled.at(1), 192.0f);  // 32*2*2 + 32*1*2
}

BOOST_AUTO_TEST_CASE(MisalignedOrIncompleteGemmInputsAreRejected)
{
  DeepSeekV41QuantizedGemm gemm;
  gemm.m = 1;
  gemm.n = 1;
  gemm.k = 48;
  gemm.a.assign(48, FP8_ONE);
  gemm.b.assign(48, FP8_ONE);
  gemm.aScales.assign(2, SCALE_ONE);
  gemm.bScales.assign(2, SCALE_ONE);
  BOOST_CHECK_THROW(referenceQuantizedGemm(gemm), std::invalid_argument);

  gemm.k = 64;
  gemm.a.assign(64, FP8_ONE);
  gemm.b.assign(64, FP8_ONE);
  gemm.aScales.assign(2, SCALE_ONE);
  gemm.bScales.assign(2, SCALE_ONE);
  auto wrongScales = gemm;
  wrongScales.aScales.assign(1, SCALE_ONE);
  BOOST_CHECK_THROW(referenceQuantizedGemm(wrongScales), std::invalid_argument);
  auto zeroScale = gemm;
  zeroScale.bScales.assign(2, 0);
  BOOST_CHECK_THROW(referenceQuantizedGemm(zeroScale), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
