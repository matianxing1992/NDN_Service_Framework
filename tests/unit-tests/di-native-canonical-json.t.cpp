#include "tests/fixtures/test-resource-paths.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <boost/test/unit_test.hpp>
#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <future>
#include <iomanip>
#include <limits>
#include <locale>
#include <random>
#include <sstream>
#include <unordered_map>
#include <vector>

using namespace ndnsf::di;

namespace {

struct RestoreRounding
{
  int saved = std::fegetround();
  ~RestoreRounding() { std::fesetround(saved); }
};

// Keep the original ascending search independent of the production formatter and cache.
std::string
referenceFloating(double value)
{
  if (!std::isfinite(value))
    throw std::invalid_argument("canonical JSON requires finite numbers");
  for (int digits = 1; digits <= std::numeric_limits<double>::max_digits10; ++digits) {
    std::stringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::scientific << std::setprecision(digits - 1) << std::abs(value);
    double parsed = 0;
    if (!(stream >> parsed) || parsed != std::abs(value))
      continue;
    const auto scientific = stream.str();
    const int exponent = std::stoi(scientific.substr(scientific.find('e') + 1));
    const std::string sign = std::signbit(value) ? "-" : "";
    if (exponent < -4 || exponent >= 16)
      return sign + scientific;
    // Let the stream place the decimal point at the same precision in fixed notation.
    stream.clear();
    stream.str(std::string{});
    stream << std::fixed << std::setprecision(std::max(1, digits - 1 - exponent))
           << std::abs(value);
    return sign + stream.str();
  }
  throw std::invalid_argument("canonical float cannot round trip");
}

void
checkFloating(double value)
{
  BOOST_TEST_CONTEXT("mode=" << std::fegetround() << " value=" << std::hexfloat << value) {
    std::string expected;
    try {
      expected = referenceFloating(value);
    }
    catch (const std::invalid_argument& reference) {
      BOOST_CHECK_EXCEPTION(nativeCanonicalJson(NativeJson(value)), std::invalid_argument,
        [&](const auto& error) { return std::string(error.what()) == reference.what(); });
      return;
    }
    BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(value)), expected);
  }
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec182CanonicalJson)

BOOST_AUTO_TEST_CASE(FrozenPythonIdentityBytes)
{
  std::ifstream file(ndnsf::test::testFixturePath("spec182/canonical-json-vectors.json").string());
  BOOST_REQUIRE(file.good());
  const auto fixture = NativeJson::parse(file);
  BOOST_REQUIRE_EQUAL(fixture.at("schema").get<std::string>(), "spec182-canonical-json-v1");
  for (const auto& row : fixture.at("rows")) {
    BOOST_CHECK_EQUAL(nativeCanonicalJson(row.at("value")), row.at("canonical").get<std::string>());
  }
}

BOOST_AUTO_TEST_CASE(NonfiniteAndInvalidUnicodeFailClosed)
{
  for (const auto value : {std::numeric_limits<double>::infinity(),
                          -std::numeric_limits<double>::infinity(),
                          std::numeric_limits<double>::quiet_NaN()}) {
    BOOST_CHECK_THROW(nativeCanonicalJson(NativeJson(value)), std::invalid_argument);
  }
  BOOST_CHECK_THROW(nativeCanonicalJson(NativeJson(std::string("\xff", 1))), NativeJson::type_error);
}

BOOST_AUTO_TEST_CASE(ParseRejectsDuplicateKeysWithoutRejectingIndependentObjects)
{
  BOOST_CHECK_THROW(nativeParseJson("{\"a\":1,\"a\":2}"), std::invalid_argument);
  BOOST_CHECK_THROW(nativeParseJson("{\"a\":{\"b\":1,\"b\":2}}"), std::invalid_argument);
  BOOST_CHECK_NO_THROW(nativeParseJson("[{\"a\":1},{\"a\":2}]"));
  BOOST_CHECK_NO_THROW(nativeParseJson("{\"a\":{\"a\":1}}"));
}

BOOST_AUTO_TEST_CASE(IntegralFloatsRetainExactFixedIdentityAcrossRoundingModes)
{
  RestoreRounding restore;
  for (const auto mode : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}) {
    BOOST_REQUIRE_EQUAL(std::fesetround(mode), 0);
    for (const std::int64_t value : {std::int64_t{1}, std::int64_t{-1},
         std::int64_t{10}, std::int64_t{-1000}, std::int64_t{999999999999999},
         std::int64_t{1000000000000000}, std::int64_t{9007199254740991},
         std::int64_t{-9007199254740991}}) {
      BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(static_cast<double>(value))),
                        std::to_string(value) + ".0");
    }
    BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(-0.0)), "-0.0");
    BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(0.0)), "0.0");
    BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(9007199254740992.0)),
                      "9007199254740992.0");
    BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(1e16)), "1e+16");
  }
}

BOOST_AUTO_TEST_CASE(IntegralShortcutPreservesJsonTypesAndFractionalFallback)
{
  BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson::array({1, 1.0, -0.0, 1.5})),
                    "[1,1.0,-0.0,1.5]");
  BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(1e-4)), "0.0001");
  BOOST_CHECK_EQUAL(nativeCanonicalJson(NativeJson(1e-5)), "1e-05");
}

BOOST_AUTO_TEST_CASE(FloatingBytesAndErrorsMatchAscendingPrecisionSearch)
{
  RestoreRounding restore;
  BOOST_REQUIRE_EQUAL(std::fesetround(FE_TONEAREST), 0);
  using Limits = std::numeric_limits<double>;
  std::vector<double> values{0.0, -0.0, Limits::quiet_NaN(), Limits::infinity(),
                             -Limits::infinity(), Limits::max(), Limits::lowest()};
  const auto addNeighbors = [&](double value) {
    values.push_back(std::nextafter(value, 0.0));
    values.push_back(value);
    values.push_back(std::nextafter(value, Limits::infinity()));
  };
  for (double value : {Limits::denorm_min(), Limits::min(), 1e-5, 1e-4, 1e15, 1e16})
    addNeighbors(value);
  for (int power : {-1021, -126, -53, -24, -1, 0, 1, 23, 52, 53, 54, 127, 1023})
    addNeighbors(std::ldexp(1.0, power));

  std::mt19937_64 random(294);
  for (unsigned i = 0; i < 512; ++i) {
    const std::uint64_t wideBits = random();
    const std::uint32_t narrowBits = static_cast<std::uint32_t>(random());
    double wide;
    float narrow;
    std::memcpy(&wide, &wideBits, sizeof(wide));
    std::memcpy(&narrow, &narrowBits, sizeof(narrow));
    if (std::isfinite(wide)) values.push_back(wide);
    if (std::isfinite(narrow)) values.push_back(static_cast<double>(narrow));
  }
  for (int mode : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}) {
    BOOST_REQUIRE_EQUAL(std::fesetround(mode), 0);
    for (double value : values)
      checkFloating(value);
  }
}

BOOST_AUTO_TEST_CASE(PromotedFloat32FractionsMatchAscendingPrecisionSearch)
{
  RestoreRounding restore;
  BOOST_REQUIRE_EQUAL(std::fesetround(FE_TONEAREST), 0);
  std::mt19937 random(29423);
  for (int exponent = -64; exponent < 0; ++exponent) {
    for (int i = 0; i < 128; ++i) {
      const auto significand = static_cast<float>(0x800000U | (random() & 0x7fffffU));
      const double value = std::ldexp(significand, exponent - 23);
      checkFloating(value);
      checkFloating(-value);
    }
  }

  // Generate centers once under nearest rounding. The two dyadic fractions
  // are exact decimal halfway cases with even and odd lower digits at precision 16.
  std::vector<float> centers{std::ldexp(65537.0f, -17), std::ldexp(65539.0f, -17)};
  for (int exponent = -64; exponent <= 0; ++exponent)
    centers.push_back(std::ldexp(1.0f, exponent));
  // Include the fixed/scientific transition and every change of decimal scale.
  for (int exponent = -20; exponent < 0; ++exponent)
    centers.push_back(static_cast<float>(std::pow(10.0, exponent)));
  for (const auto mode : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}) {
    BOOST_REQUIRE_EQUAL(std::fesetround(mode), 0);
    for (const float center : centers) {
      for (const double value : {std::nextafter(center, 0.0f), center,
                                 std::nextafter(center, 2.0f)}) {
        // An adjacent FP64 value must never be rounded to its nearest FP32 input.
        for (double x : {std::nextafter(value, 0.0), value, std::nextafter(value, 2.0)}) {
          checkFloating(x);
          checkFloating(-x);
        }
      }
    }
  }
}

BOOST_AUTO_TEST_CASE(FloatingCachePreservesCollisionsSaturationAndRounding)
{
  RestoreRounding restore;
  const auto check = [](double value) {
    std::string expected;
    try { expected = canonical_json_detail::floatingUncached(value); }
    catch (const std::invalid_argument&) {
      BOOST_CHECK_THROW(canonical_json_detail::floating(value), std::invalid_argument);
      return;
    }
    BOOST_CHECK_EQUAL(canonical_json_detail::floating(value), expected);
  };
  BOOST_REQUIRE_EQUAL(std::fesetround(FE_TONEAREST), 0);
  std::unordered_map<std::size_t, double> buckets;
  bool collided = false;
  std::vector<double> values;
  for (unsigned i = 0; i < 256; ++i) {
    const double value = 0.125 + i / 17.0;
    values.push_back(value);
    const auto entry = buckets.emplace(std::hash<double>{}(value) % 64, value);
    if (!entry.second && entry.first->second != value) {
      check(entry.first->second); check(value); check(entry.first->second);
      collided = true;
    }
    check(value); check(value);
  }
  BOOST_REQUIRE(collided);
  for (int mode : {FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO, FE_TONEAREST}) {
    BOOST_REQUIRE_EQUAL(std::fesetround(mode), 0);
    for (auto it = values.rbegin(); it != values.rend(); ++it) check(*it);
    for (double value : {0.1, -0.1, 0.35, -0.35, 1e-5, 1e16,
                        std::numeric_limits<double>::denorm_min()}) check(value);
  }
}

BOOST_AUTO_TEST_CASE(FloatingCacheOwnsValuesAcrossThreadLifetimes)
{
  for (unsigned wave = 0; wave < 3; ++wave) {
    std::vector<std::future<bool>> workers;
    for (unsigned thread = 0; thread < 4; ++thread) {
      workers.emplace_back(std::async(std::launch::async, [thread] {
        for (unsigned i = 0; i < 512; ++i) {
          const double value = i % 2 ? 0.35 : 0.125 + (i + thread) / 17.0;
          if (canonical_json_detail::floating(value) !=
              canonical_json_detail::floatingUncached(value)) return false;
        }
        return true;
      }));
    }
    for (auto& worker : workers) BOOST_CHECK(worker.get());
  }
}

BOOST_AUTO_TEST_SUITE_END()
