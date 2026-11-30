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

BOOST_AUTO_TEST_CASE(ObjectsAreGroupedWithoutSplittingAnyObject)
{
  // Six 90 GB objects with a 96.48 GB part limit: one object per part.
  const std::vector<std::uint64_t> objects(6, 90'000'000'000ULL);
  const auto plan = nativePlanStoredModelPartitionByObjects(
    objects, 96'480'000'000ULL, 6);
  BOOST_REQUIRE_EQUAL(plan.partBytes.size(), 6u);
  BOOST_CHECK_EQUAL(plan.totalObjects, 6u);
  for (const auto bytes : plan.partBytes)
    BOOST_CHECK_EQUAL(bytes, 90'000'000'000ULL);
  for (const auto count : plan.objectsPerPart)
    BOOST_CHECK_EQUAL(count, 1u);

  // Smaller objects pack several per part; order and conservation hold.
  const std::vector<std::uint64_t> small = {10, 20, 30, 40, 50};
  const auto packed = nativePlanStoredModelPartitionByObjects(small, 50, 1);
  // Contiguous greedy grouping: [10,20] [30] [40] [50].
  BOOST_REQUIRE_EQUAL(packed.partBytes.size(), 4u);
  BOOST_CHECK_EQUAL(packed.partBytes.at(0), 30u);
  BOOST_CHECK_EQUAL(packed.partBytes.at(1), 30u);
  BOOST_CHECK_EQUAL(packed.partBytes.at(2), 40u);
  BOOST_CHECK_EQUAL(packed.partBytes.at(3), 50u);
  BOOST_CHECK_EQUAL(packed.objectsPerPart.at(0), 2u);
  BOOST_CHECK_EQUAL(packed.objectsPerPart.at(1), 1u);
  BOOST_CHECK_EQUAL(packed.objectsPerPart.at(2), 1u);
  BOOST_CHECK_EQUAL(packed.objectsPerPart.at(3), 1u);
  std::uint64_t sum = 0;
  for (const auto bytes : packed.partBytes)
    sum += bytes;
  BOOST_CHECK_EQUAL(sum, 150u);

  // An object over the limit, empty input or an unreachable part count fails.
  BOOST_CHECK_THROW(nativePlanStoredModelPartitionByObjects({51}, 50, 1),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativePlanStoredModelPartitionByObjects({}, 50, 1),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativePlanStoredModelPartitionByObjects({10, 20, 30}, 40, 3),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ObjectPlanMustMatchTheSealedManifestParts)
{
  NativeStoredModelManifest manifest;
  manifest.modelDigest = "sha256:" + std::string(64, '1');
  manifest.canonicalGraphDigest = "sha256:" + std::string(64, '2');
  manifest.initializerDigest = "sha256:" + std::string(64, '3');
  manifest.modelKey = "/deepseek/spec273/full";
  for (std::size_t index = 0; index < 2; ++index) {
    NativeStoredModelPart part;
    part.partId = std::to_string(index + 1);
    part.root = ndn::Name("/ndnsf/spec273/model/part-" + std::to_string(index + 1));
    part.manifest = part.root;
    part.rootWireDigest = "sha256:" + std::string(64, 'a' + static_cast<char>(index));
    part.catalogDigest = "sha256:" + std::string(64, 'b');
    part.materialBytes = 1000;
    part.objectCount = 2;
    part.bundleBytes = 64 * 1024;
    part.covers.push_back("/deepseek/spec273/pipeline/stage/" + std::to_string(index));
    manifest.parts.push_back(part);
  }
  const std::vector<std::uint64_t> objects = {400, 600, 400, 600};
  const auto plan = nativePlanStoredModelPartitionByObjects(objects, 1000, 2);
  BOOST_REQUIRE_EQUAL(plan.partBytes.size(), 2u);
  BOOST_CHECK_NO_THROW(nativeValidateStoredModelPartitionAgainstManifest(plan, manifest));

  auto tooLarge = plan;
  tooLarge.partBytes.at(0) = 1001;
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionAgainstManifest(tooLarge, manifest),
                    std::invalid_argument);
  auto wrongCount = plan;
  wrongCount.objectsPerPart.at(1) = 1;
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionAgainstManifest(wrongCount, manifest),
                    std::invalid_argument);
  auto fewerParts = plan;
  fewerParts.partBytes.pop_back();
  fewerParts.objectsPerPart.pop_back();
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionAgainstManifest(fewerParts, manifest),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
