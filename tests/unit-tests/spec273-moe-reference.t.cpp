// Spec273 T40c groundwork: independent MoE routing, Sinkhorn and sink softmax.
//
// These references are the oracle for the routing/attention kernels and the
// frozen full-model comparison; they use only the declared math, no device code.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-moe.hpp"

#include <boost/test/unit_test.hpp>

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

using namespace ndnsf::di::deepseek;

namespace {

bool
closeTo(float left, float right, float tolerance = 1e-6f)
{
  return std::abs(left - right) <= tolerance;
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273MoeReference)

BOOST_AUTO_TEST_CASE(RoutingSelectsTopKExpertsWithNormalizedWeights)
{
  // Token 0 clearly prefers experts 0 and 2; token 1 is a tie resolved by id.
  const std::vector<float> logits = {10.0f, -10.0f, 5.0f, -5.0f, 0.0f, 0.0f, 0.0f, 0.0f};
  const auto routes = referenceMoeRouting(logits, 2, 4, 2);
  BOOST_REQUIRE_EQUAL(routes.size(), 2u);
  BOOST_CHECK_EQUAL(routes.at(0).expertIds.at(0), 0u);
  BOOST_CHECK_EQUAL(routes.at(0).expertIds.at(1), 2u);
  BOOST_CHECK(closeTo(routes.at(0).weights.at(0) + routes.at(0).weights.at(1), 1.0f));
  BOOST_CHECK(routes.at(0).weights.at(0) > routes.at(0).weights.at(1));
  BOOST_CHECK_EQUAL(routes.at(1).expertIds.at(0), 0u);
  BOOST_CHECK_EQUAL(routes.at(1).expertIds.at(1), 1u);
  BOOST_CHECK(closeTo(routes.at(1).weights.at(0), 0.5f));
  BOOST_CHECK(closeTo(routes.at(1).weights.at(1), 0.5f));

  // A single expert receives the whole gate.
  const auto single = referenceMoeRouting({0.0f}, 1, 1, 1);
  BOOST_CHECK(closeTo(single.at(0).weights.at(0), 1.0f));

  BOOST_CHECK_THROW(referenceMoeRouting({0.0f}, 1, 1, 2), std::invalid_argument);
  BOOST_CHECK_THROW(referenceMoeRouting({0.0f}, 2, 1, 1), std::invalid_argument);
  BOOST_CHECK_THROW(referenceMoeRouting({std::numeric_limits<float>::quiet_NaN()},
                                        1, 1, 1), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(SinkhornNormalizesTowardDoublyStochastic)
{
  const auto uniform = referenceSinkhorn({1.0f, 1.0f, 1.0f, 1.0f}, 2, 2, 8);
  for (const auto value : uniform)
    BOOST_CHECK(closeTo(value, 0.5f));

  const auto normalized = referenceSinkhorn({1.0f, 2.0f, 3.0f, 4.0f}, 2, 2, 50);
  float rowSum = 0.0f;
  for (std::uint64_t row = 0; row < 2; ++row) {
    rowSum = 0.0f;
    for (std::uint64_t col = 0; col < 2; ++col)
      rowSum += normalized.at(row * 2 + col);
    BOOST_CHECK_SMALL(rowSum - 1.0f, 1e-3f);
  }
  for (std::uint64_t col = 0; col < 2; ++col) {
    float colSum = 0.0f;
    for (std::uint64_t row = 0; row < 2; ++row)
      colSum += normalized.at(row * 2 + col);
    BOOST_CHECK_SMALL(colSum - 1.0f, 1e-3f);
  }
  // Every entry stays a positive probability mass.
  for (const auto value : normalized)
    BOOST_CHECK(value > 0.0f && value < 1.0f);

  BOOST_CHECK_THROW(referenceSinkhorn({1.0f, 0.0f}, 1, 2, 4), std::invalid_argument);
  BOOST_CHECK_THROW(referenceSinkhorn({}, 0, 0, 4), std::invalid_argument);
  BOOST_CHECK_THROW(referenceSinkhorn({1.0f, 1.0f}, 1, 2, 0), std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(AttentionSinkAddsOneSoftmaxClass)
{
  const auto softmax = referenceAttentionSinkSoftmax({1.0f, 0.0f}, 0.0f);
  BOOST_REQUIRE_EQUAL(softmax.size(), 3u);
  float total = 0.0f;
  for (const auto value : softmax)
    total += value;
  BOOST_CHECK(closeTo(total, 1.0f));
  // exp(1), exp(0), exp(0) normalized.
  const auto denominator = static_cast<float>(std::exp(1.0) + 2.0);
  BOOST_CHECK(closeTo(softmax.at(0), static_cast<float>(std::exp(1.0)) / denominator));
  BOOST_CHECK(closeTo(softmax.at(2), 1.0f / denominator));

  // Equal scores with a very negative sink keep the sink class near zero.
  const auto suppressed = referenceAttentionSinkSoftmax({0.0f, 0.0f}, -100.0f);
  BOOST_CHECK(closeTo(suppressed.at(0), 0.5f));
  BOOST_CHECK(closeTo(suppressed.at(1), 0.5f));
  BOOST_CHECK(suppressed.at(2) < 1e-5f);

  BOOST_CHECK_THROW(referenceAttentionSinkSoftmax({}, 0.0f), std::invalid_argument);
  BOOST_CHECK_THROW(referenceAttentionSinkSoftmax({0.0f},
                    std::numeric_limits<float>::infinity()), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(GroupLimitedRoutingSelectsFromTopGroupsOnly)
{
  // Two groups of three experts: group 0 clearly dominates the group score.
  const std::vector<float> logits = {10.0f, 8.0f, 0.0f, 2.0f, 2.0f, 2.0f};
  const auto routes = referenceGroupLimitedMoeRouting(logits, 1, 6, 2, 1, 2);
  BOOST_REQUIRE_EQUAL(routes.size(), 1u);
  BOOST_REQUIRE_EQUAL(routes.at(0).expertIds.size(), 2u);
  BOOST_CHECK_EQUAL(routes.at(0).expertIds.at(0), 0u);
  BOOST_CHECK_EQUAL(routes.at(0).expertIds.at(1), 1u);
  BOOST_CHECK(closeTo(routes.at(0).weights.at(0) + routes.at(0).weights.at(1), 1.0f));

  // The group bias affects group admission, not the reported weights.
  const auto biased = referenceGroupLimitedMoeRouting(
    logits, 1, 6, 2, 1, 2, {0.0f, 0.0f, 0.0f, 5.0f, 5.0f, 5.0f});
  BOOST_CHECK_EQUAL(biased.at(0).expertIds.at(0), 3u);
  BOOST_CHECK_EQUAL(biased.at(0).expertIds.at(1), 4u);
  BOOST_CHECK(closeTo(biased.at(0).weights.at(0) + biased.at(0).weights.at(1), 1.0f));

  // With no group limit the result matches the plain top-K routing.
  const auto global = referenceMoeRouting(logits, 1, 6, 2);
  const auto unlimited = referenceGroupLimitedMoeRouting(logits, 1, 6, 2, 2, 2);
  BOOST_CHECK(global.at(0).expertIds == unlimited.at(0).expertIds);
  BOOST_CHECK(closeTo(global.at(0).weights.at(0), unlimited.at(0).weights.at(0)));
  BOOST_CHECK(closeTo(global.at(0).weights.at(1), unlimited.at(0).weights.at(1)));

  BOOST_CHECK_THROW(referenceGroupLimitedMoeRouting(logits, 1, 6, 4, 1, 2),
                    std::invalid_argument);
  BOOST_CHECK_THROW(referenceGroupLimitedMoeRouting(logits, 1, 6, 2, 3, 2),
                    std::invalid_argument);
  BOOST_CHECK_THROW(referenceGroupLimitedMoeRouting(logits, 1, 6, 2, 1, 4),
                    std::invalid_argument);
  BOOST_CHECK_THROW(referenceGroupLimitedMoeRouting(logits, 1, 6, 2, 1, 2,
                                                    {1.0f}),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
