// Spec273 T13b groundwork: multi-part publication byte plan.
//
// The plan must cover the model exactly once, keep every part inside the C11
// material limit and reject a model whose geometry needs more parts than the
// limit allows before a single packet is published.

#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-partition.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-manifest.hpp"

#include <boost/test/unit_test.hpp>

#include <limits>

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
  // The remainder is spread over the first parts so no part exceeds the limit.
  BOOST_CHECK_EQUAL(remainder.partBytes.at(0), 4u);
  BOOST_CHECK_EQUAL(remainder.partBytes.at(1), 3u);
  BOOST_CHECK_EQUAL(remainder.partBytes.at(2), 3u);
  // 14/4 used to reject a feasible input by putting 5 bytes on the last part.
  const auto feasible = nativePlanStoredModelPartition(14, 4, 4);
  BOOST_REQUIRE_EQUAL(feasible.partBytes.size(), 4u);
  for (const auto bytes : feasible.partBytes)
    BOOST_CHECK_LE(bytes, 4u);
  BOOST_CHECK_EQUAL(feasible.partBytes.at(0), 4u);
  BOOST_CHECK_EQUAL(feasible.partBytes.at(1), 4u);
  BOOST_CHECK_EQUAL(feasible.partBytes.at(2), 3u);
  BOOST_CHECK_EQUAL(feasible.partBytes.at(3), 3u);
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

BOOST_AUTO_TEST_CASE(ObjectsArePlacedIntoThePartThatCoversThem)
{
  NativeStoredModelManifest manifest;
  manifest.modelDigest = "sha256:" + std::string(64, '1');
  manifest.canonicalGraphDigest = "sha256:" + std::string(64, '2');
  manifest.initializerDigest = "sha256:" + std::string(64, '3');
  manifest.producer = ndn::Name("/ndnsf");
  manifest.sourceRevision = "spec273-fixture";
  NativeStoredModelPart part;
  part.partId = "1";
  part.root = ndn::Name("/ndnsf/spec273/model/part-1");
  part.manifest = part.root;
  part.rootWireDigest = "sha256:" + std::string(64, 'a');
  part.catalogDigest = "sha256:" + std::string(64, 'b');
  part.materialBytes = 1000;
  part.objectCount = 2;
  part.bundleBytes = 64 * 1024;
  part.covers = {"role:stage/0"};
  manifest.parts.push_back(part);
  part.partId = "2";
  part.root = ndn::Name("/ndnsf/spec273/model/part-2");
  part.manifest = part.root;
  part.rootWireDigest = "sha256:" + std::string(64, 'c');
  part.materialBytes = 1000;
  part.covers = {"role:stage/1"};
  manifest.parts.push_back(part);

  const std::vector<NativeStoredModelObjectPlacement> objects = {
    {"o1", 400, {"role:stage/0"}},
    {"o2", 600, {"role:stage/0"}},
    {"o3", 400, {"role:stage/1"}},
    {"o4", 600, {"role:stage/1"}},
  };
  const auto ids = nativePlanStoredModelObjectParts(manifest, objects);
  BOOST_REQUIRE_EQUAL(ids.size(), 2u);
  BOOST_CHECK(ids.at(0) == std::vector<std::string>({"o1", "o2"}));
  BOOST_CHECK(ids.at(1) == std::vector<std::string>({"o3", "o4"}));

  auto ambiguous = objects;
  ambiguous.at(0).covers = {"role:stage/0", "role:stage/1"};
  BOOST_CHECK_THROW(nativePlanStoredModelObjectParts(manifest, ambiguous),
                    std::invalid_argument);
  auto uncovered = objects;
  uncovered.at(0).covers = {"role:stage/9"};
  BOOST_CHECK_THROW(nativePlanStoredModelObjectParts(manifest, uncovered),
                    std::invalid_argument);
  auto overBudget = objects;
  overBudget.at(0).bytes = 5000;
  BOOST_CHECK_THROW(nativePlanStoredModelObjectParts(manifest, overBudget),
                    std::invalid_argument);
  auto missingPart = objects;
  missingPart.pop_back();
  missingPart.pop_back();
  BOOST_CHECK_THROW(nativePlanStoredModelObjectParts(manifest, missingPart),
                    std::invalid_argument);
  auto duplicate = objects;
  duplicate.at(1).objectId = "o1";
  BOOST_CHECK_THROW(nativePlanStoredModelObjectParts(manifest, duplicate),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(ObjectPlanMustMatchTheSealedManifestParts)
{
  NativeStoredModelManifest manifest;
  manifest.modelDigest = "sha256:" + std::string(64, '1');
  manifest.canonicalGraphDigest = "sha256:" + std::string(64, '2');
  manifest.initializerDigest = "sha256:" + std::string(64, '3');
  manifest.producer = ndn::Name("/ndnsf");
  manifest.sourceRevision = "spec273-fixture";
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


BOOST_AUTO_TEST_CASE(CoverageValidationRejectsShortFillAndSwappedObjects)
{
  const std::vector<std::uint64_t> objects = {400, 600, 400, 600};
  const auto plan = nativePlanStoredModelPartitionByObjects(objects, 1000, 2);
  const std::vector<std::vector<std::string>> idsByPart = {{"a", "b"}, {"c", "d"}};
  const std::map<std::string, std::uint64_t> bytes = {
    {"a", 400}, {"b", 600}, {"c", 400}, {"d", 600}};
  BOOST_CHECK_NO_THROW(nativeValidateStoredModelPartitionCoverage(plan, idsByPart, bytes));

  // A short-filled part (declared bytes smaller than its objects) is rejected.
  auto shortFill = plan;
  shortFill.partBytes.at(0) = 900;
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionCoverage(shortFill, idsByPart, bytes),
                    std::invalid_argument);
  // An object appearing twice is rejected even when the shape matches.
  const std::vector<std::vector<std::string>> duplicate = {{"a", "b"}, {"b", "d"}};
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionCoverage(plan, duplicate, bytes),
                    std::invalid_argument);
  // Missing coverage is rejected.
  const std::vector<std::vector<std::string>> missing = {{"a", "b"}, {"c"}};
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionCoverage(plan, missing, bytes),
                    std::invalid_argument);
  // An unknown object has no sealed byte size.
  const std::vector<std::vector<std::string>> unknown = {{"a", "x"}, {"c", "d"}};
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionCoverage(plan, unknown, bytes),
                    std::invalid_argument);
  // Equal-size objects swapped between parts pass every byte/count check, so an
  // authoritative ownership map is required to catch the swap.
  const std::map<std::string, std::string> ownership = {
    {"a", "1"}, {"b", "1"}, {"c", "2"}, {"d", "2"}};
  const std::vector<std::vector<std::string>> swapped = {{"a", "c"}, {"b", "d"}};
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionCoverage(plan, swapped, bytes),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativeValidateStoredModelPartitionCoverage(plan, swapped, bytes, ownership),
                    std::invalid_argument);
  const std::vector<std::vector<std::string>> canonical = {{"a", "b"}, {"c", "d"}};
  BOOST_CHECK_NO_THROW(nativeValidateStoredModelPartitionCoverage(plan, canonical, bytes,
                                                                  ownership));
}


BOOST_AUTO_TEST_CASE(ObjectGroupingDoesNotWrapTheByteSum)
{
  // The uint64 sum of these two objects wraps to zero. The grouping must not
  // silently produce a zero-byte part: it splits them across two parts.
  const std::vector<std::uint64_t> objects{
    std::numeric_limits<std::uint64_t>::max(), 1};
  const auto plan = nativePlanStoredModelPartitionByObjects(
    objects, std::numeric_limits<std::uint64_t>::max(), 1);
  BOOST_REQUIRE_EQUAL(plan.partBytes.size(), 2u);
  BOOST_CHECK_EQUAL(plan.partBytes.at(0), std::numeric_limits<std::uint64_t>::max());
  BOOST_CHECK_EQUAL(plan.partBytes.at(1), 1u);
  BOOST_CHECK_EQUAL(plan.totalObjects, 2u);
}

BOOST_AUTO_TEST_CASE(PartitionAcceptsTheLargestValid64BitExtent)
{
  const auto plan = nativePlanStoredModelPartition(
    std::numeric_limits<std::uint64_t>::max(),
    std::numeric_limits<std::uint64_t>::max(), 1);
  BOOST_REQUIRE_EQUAL(plan.partBytes.size(), 1u);
  BOOST_CHECK_EQUAL(plan.partBytes.front(), std::numeric_limits<std::uint64_t>::max());
  BOOST_CHECK_EQUAL(plan.totalBytes, std::numeric_limits<std::uint64_t>::max());
}

BOOST_AUTO_TEST_SUITE_END()
