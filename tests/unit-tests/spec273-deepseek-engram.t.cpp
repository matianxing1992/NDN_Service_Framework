// Spec273 T23b first slice: Engram placement plan.
//
// host-gather keeps one read-only host module per Engram layer shared by the
// Provider ranks; tp-row-shard slices the declared Engram row axis per rank.
// The plan fails closed without a placement or a legal/shardable geometry.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-engram.hpp"

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

using namespace ndnsf::di::deepseek;

namespace {

std::string
layerJson(std::uint64_t index, bool engram)
{
  const std::string prefix = "layer" + std::to_string(index);
  return std::string("{\"index\":") + std::to_string(index) +
    ",\"attention\":\"SWA\",\"compression\":\"none\",\"engram\":" +
    (engram ? "true" : "false") + ",\"nodes\":[\"n" + std::to_string(index) + "\"]," +
    "\"kvProducer\":null,\"indexKProducer\":null,\"candidateMaskProducer\":null," +
    "\"indexSource\":false,\"candidateSource\":false,\"candidateConsumer\":false," +
    "\"stateSlots\":[" +
    "{\"name\":\"" + prefix + ".window_kv\",\"dtype\":\"float32\",\"shape\":[4,64]," +
    "\"validRegion\":{\"kind\":\"window\",\"capacity\":4,\"ratio\":0}}," +
    "{\"name\":\"" + prefix + ".cursor\",\"dtype\":\"int64\",\"shape\":[1]," +
    "\"validRegion\":{\"kind\":\"count\",\"capacity\":32,\"ratio\":0}}]}";
}

std::string
factsJson(bool engramLayer, const std::string& mode, bool rowAxis)
{
  const std::string rowAxisJson = rowAxis
    ? ",{\"name\":\"engram_rows\",\"kind\":\"hidden\",\"extent\":1024,"
      "\"blockMultiple\":32,\"replicable\":false,\"stateOwner\":false}"
    : "";
  return std::string("{\"schema\":\"ndnsf-di-deepseek-v41-facts-v2\",") +
    "\"adapterId\":\"deepseek-v41\",\"modelName\":\"spec273-engram\"," +
    "\"revision\":\"rev-1\",\"layerCount\":2,\"hiddenSize\":64," +
    "\"engram\":{\"layers\":" + (engramLayer ? std::string("[1]") : std::string("[]")) +
    ",\"layout\":\"" + mode + "\"}," +
    "\"generation\":{\"tokenInputName\":\"input_ids\",\"vocabularySize\":64," +
    "\"eosTokenIds\":[63],\"positionInputPolicy\":\"\",\"maxContextTokens\":32}," +
    "\"nonModelInputMaxBytes\":1024,\"nonModelInputMaxTensors\":8," +
    "\"layers\":[" + layerJson(0, false) + "," + layerJson(1, engramLayer) + "]," +
    "\"legalWholeLayerCuts\":[1]," +
    "\"parallel\":{\"shardableAxes\":[" +
    "{\"name\":\"hidden\",\"kind\":\"hidden\",\"extent\":64,\"blockMultiple\":1," +
    "\"replicable\":false,\"stateOwner\":false}" + rowAxisJson + "]," +
    "\"expertParallel\":{\"count\":384,\"topK\":6,\"shardMultiple\":1}," +
    "\"blockMultiple\":32,\"legalDegrees\":[1,2,4,8],\"engramMode\":\"" + mode +
    "\"}}";
}

void
expectFailure(const std::string& mode, bool rowAxis, std::uint64_t degree,
              const std::string& message)
{
  try {
    const auto facts = DeepSeekV41Facts::fromJson(factsJson(true, mode, rowAxis));
    (void)nativeDeepSeekEngramPlan(facts, degree);
    BOOST_FAIL("expected Engram plan rejection");
  }
  catch (const std::exception& error) {
    BOOST_CHECK_MESSAGE(std::string(error.what()).find(message) != std::string::npos,
                        "expected '" << message << "' in: " << error.what());
  }
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273DeepSeekEngram)

BOOST_AUTO_TEST_CASE(NoEngramLayersNeedNoPlacement)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(false, "host-gather", false));
  BOOST_CHECK(nativeDeepSeekEngramPlan(facts, 4).empty());
}

BOOST_AUTO_TEST_CASE(HostGatherSharesOneModuleAcrossRanks)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(true, "host-gather", false));
  const auto plan = nativeDeepSeekEngramPlan(facts, 4);
  BOOST_REQUIRE_EQUAL(plan.size(), 1u);
  const auto& spec = plan.front();
  BOOST_CHECK_EQUAL(spec.layer, 1u);
  BOOST_CHECK_EQUAL(spec.placement, "host-gather");
  BOOST_CHECK_EQUAL(spec.opType, "ndnsf.deepseek::EngramGather");
  BOOST_CHECK_EQUAL(spec.hostModuleId, "deepseek.engram.layer1");
  BOOST_REQUIRE_EQUAL(spec.ranks.size(), 4u);
  BOOST_CHECK_EQUAL(spec.ranks.front(), 0u);
  BOOST_CHECK_EQUAL(spec.ranks.back(), 3u);
  BOOST_CHECK_EQUAL(spec.rowsPerTokenMax, 24u);
  BOOST_CHECK_EQUAL(spec.encodedBytesPerToken, 24u * (256u + 8u));
  BOOST_CHECK_EQUAL(spec.outputBytesPerToken, 24u * 256u * 2u);
}

BOOST_AUTO_TEST_CASE(RowShardSlicesTheEngramRowsPerRank)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(true, "tp-row-shard", true));
  const auto plan = nativeDeepSeekEngramPlan(facts, 4);
  BOOST_REQUIRE_EQUAL(plan.size(), 4u);
  std::uint64_t next = 0;
  for (std::uint64_t rank = 0; rank < 4; ++rank) {
    const auto& spec = plan.at(rank);
    BOOST_CHECK_EQUAL(spec.placement, "tp-row-shard");
    BOOST_CHECK(spec.hostModuleId.empty());
    BOOST_CHECK_EQUAL(spec.rowExtent, 1024u);
    BOOST_CHECK_EQUAL(spec.rowBegin, next);
    BOOST_CHECK_EQUAL(spec.rowEnd, next + 256);
    BOOST_REQUIRE_EQUAL(spec.ranks.size(), 1u);
    BOOST_CHECK_EQUAL(spec.ranks.front(), rank);
    next = spec.rowEnd;
  }
  BOOST_CHECK_EQUAL(next, 1024u);
}

BOOST_AUTO_TEST_CASE(InvalidPlacementsFailClosed)
{
  // Engram layers without a placement are rejected.
  expectFailure("none", false, 1, "host-gather or tp-row-shard");
  // tp-row-shard requires the declared row axis.
  expectFailure("tp-row-shard", false, 4, "engram_rows");
  // Degree 3 is not one of the legal degrees.
  expectFailure("host-gather", false, 3, "legal degree");
}

BOOST_AUTO_TEST_SUITE_END()
