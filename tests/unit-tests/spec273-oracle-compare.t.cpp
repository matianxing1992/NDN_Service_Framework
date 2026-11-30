// Spec273 T42 groundwork: frozen-oracle comparison over every required round.
//
// The comparison is intentionally strict: a missing/extra round, token mismatch,
// logits outside tolerance, missing state coverage or non-finite values fail with
// the first mismatching round instead of an aggregate score.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle.hpp"

#include <boost/test/unit_test.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

using namespace ndnsf::di::deepseek;

namespace {

DeepSeekV41OracleRound
round(std::int64_t token, float logit, float state)
{
  DeepSeekV41OracleRound value;
  value.tokens = {token};
  value.logits = {logit, 0.5f};
  value.states["compress_kv"] = {state, state * 2.0f};
  return value;
}

DeepSeekV41OraclePolicy
policy()
{
  DeepSeekV41OraclePolicy value;
  value.logitsAbsoluteTolerance = 1e-3f;
  value.stateAbsoluteTolerance = 1e-4f;
  return value;
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273OracleCompare)

BOOST_AUTO_TEST_CASE(IdenticalRoundsMatchEveryRound)
{
  const std::vector<DeepSeekV41OracleRound> reference = {round(1, 0.25f, 1.0f),
                                                         round(2, 0.75f, 2.0f)};
  const auto comparison = nativeCompareDeepSeekOracle(reference, reference, policy());
  BOOST_CHECK(comparison.matched);
  BOOST_CHECK(comparison.reason.empty());
  BOOST_CHECK_EQUAL(comparison.firstMismatchRound, 2u);
}

BOOST_AUTO_TEST_CASE(TokenLogitAndStateMismatchesFailAtTheirRound)
{
  const std::vector<DeepSeekV41OracleRound> reference = {round(1, 0.25f, 1.0f),
                                                         round(2, 0.75f, 2.0f)};

  auto wrongToken = reference;
  wrongToken.at(1).tokens = {3};
  auto comparison = nativeCompareDeepSeekOracle(reference, wrongToken, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK_EQUAL(comparison.firstMismatchRound, 1u);
  BOOST_CHECK_EQUAL(comparison.reason, "token id differs");

  auto wrongLogit = reference;
  wrongLogit.at(0).logits.at(0) = 0.30f;   // outside 1e-3
  comparison = nativeCompareDeepSeekOracle(reference, wrongLogit, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK_EQUAL(comparison.firstMismatchRound, 0u);

  auto wrongState = reference;
  wrongState.at(1).states["compress_kv"].at(0) = 2.1f;
  comparison = nativeCompareDeepSeekOracle(reference, wrongState, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK_EQUAL(comparison.firstMismatchRound, 1u);
  BOOST_CHECK(comparison.reason.find("compress_kv") != std::string::npos);

  auto missingState = reference;
  missingState.at(0).states.clear();
  comparison = nativeCompareDeepSeekOracle(reference, missingState, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("missing") != std::string::npos);

  auto shortState = reference;
  shortState.at(0).states["compress_kv"] = {1.0f};
  comparison = nativeCompareDeepSeekOracle(reference, shortState, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("length") != std::string::npos);

  auto nonFinite = reference;
  nonFinite.at(0).logits.at(1) = std::numeric_limits<float>::quiet_NaN();
  comparison = nativeCompareDeepSeekOracle(reference, nonFinite, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("finite") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(RoundCoverageAndPolicyAreStrict)
{
  const std::vector<DeepSeekV41OracleRound> reference = {round(1, 0.25f, 1.0f),
                                                         round(2, 0.75f, 2.0f)};
  std::vector<DeepSeekV41OracleRound> shortCandidate = reference;
  shortCandidate.pop_back();
  auto comparison = nativeCompareDeepSeekOracle(reference, shortCandidate, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("missing") != std::string::npos);

  auto extraCandidate = reference;
  extraCandidate.push_back(round(3, 0.5f, 3.0f));
  comparison = nativeCompareDeepSeekOracle(reference, extraCandidate, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("extra") != std::string::npos);

  BOOST_CHECK_THROW(nativeCompareDeepSeekOracle({}, reference, policy()),
                    std::invalid_argument);
  auto negative = policy();
  negative.stateAbsoluteTolerance = -1.0f;
  BOOST_CHECK_THROW(nativeCompareDeepSeekOracle(reference, reference, negative),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
