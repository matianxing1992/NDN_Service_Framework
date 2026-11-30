// Spec273 T13b groundwork: multi-part publication byte plan.
//
// The plan must cover the model exactly once, keep every part inside the C11
// material limit and reject a model whose geometry needs more parts than the
// limit allows before a single packet is published.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-partition.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <numeric>

using namespace ndnsf::di;

BOOST_AUTO_TEST_SUITE(Spec273PartitionPlan)

BOOST_AUTO_TEST_CASE(FullModelSplitsIntoAtLeastSixParts)
{
  // 510.29 GB model with the frozen 96.48 GB per-part material limit.
  const std::uint64_t total = 510'290'000'000ULL;
  const std::uint64_t limit = 96'480'000'000ULL;
  const auto plan = nativePlanStoredModelPartition(total, limit, 6);
  BOOST_CHECK_GE(plan.partBytes.size(), 6u);
  std::uint64_t sum = 0;
  for (const auto bytes : plan.partBytes) {
    BOOST_CHECK_LE(bytes, limit);
    sum += bytes;
  }
  BOOST_CHECK_EQUAL(sum, total);
  BOOST_CHECK_EQUAL(plan.totalBytes, total);
  BOOST_CHECK_EQUAL(plan.maxPartBytes, limit);
  // The frozen part limit constant agrees with the planner input.
  BOOST_CHECK_EQUAL(limit, STORED_MODEL_PART_MATERIAL_LIMIT);
}

BOOST_AUTO_TEST_CASE(ExactAndSmallPlansStayExact)
{
  const auto exact = nativePlanStoredModelPartition(96'480'000'000ULL,
                                                    96'480'000'000ULL, 1);
  BOOST_REQUIRE_EQUAL(exact.partBytes.size(), 1u);
  BOOST_CHECK_EQUAL(exact.partBytes.front(), 96'480'000'000ULL);

  const auto component = nativePlanStoredModelPartition(11'860'000'000ULL,
                                                        96'480'000'000ULL, 1);
  BOOST_REQUIRE_EQUAL(component.partBytes.size(), 1u);
  BOOST_CHECK_EQUAL(component.partBytes.front(), 11'860'000'000ULL);

  const auto remainder = nativePlanStoredModelPartition(10, 4, 1);
  BOOST_REQUIRE_EQUAL(remainder.partBytes.size(), 3u);
  // Even split with the remainder on the last part.
  BOOST_CHECK_EQUAL(remainder.partBytes.at(0), 3u);
  BOOST_CHECK_EQUAL(remainder.partBytes.at(1), 3u);
  BOOST_CHECK_EQUAL(remainder.partBytes.at(2), 4u);
}

BOOST_AUTO_TEST_CASE(ImpossibleOrInvalidPlansAreRejected)
{
  // The limit cannot reach the required six parts.
  BOOST_CHECK_THROW(nativePlanStoredModelPartition(600'000'000'000ULL,
                                                   96'480'000'000ULL, 8),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativePlanStoredModelPartition(0, 1, 1), std::invalid_argument);
  BOOST_CHECK_THROW(nativePlanStoredModelPartition(1, 0, 1), std::invalid_argument);
  BOOST_CHECK_THROW(nativePlanStoredModelPartition(1, 1, 0), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
