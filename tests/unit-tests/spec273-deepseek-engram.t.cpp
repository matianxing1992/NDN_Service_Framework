// Spec273 T23b first slice: Engram placement plan.
//
// host-gather keeps one read-only host module per Engram layer shared by the
// Provider ranks; tp-row-shard slices the declared Engram row axis per rank.
// The plan fails closed without a placement or a legal/shardable geometry.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-engram.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/host-module.hpp"

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

using namespace ndnsf::di::deepseek;
using ndnsf::di::NativeHostModuleDescriptor;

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

NativeHostModuleDescriptor
hostModule(const std::string& moduleId = "deepseek.engram.layer1",
           std::uint64_t rowBytes = 264)
{
  NativeHostModuleDescriptor descriptor;
  descriptor.moduleId = moduleId;
  descriptor.path = "/tmp/spec273-engram-table.bin";
  descriptor.tableDigest = "sha256:" + std::string(64, 'a');
  descriptor.rowCount = 1000;
  descriptor.rowBytes = rowBytes;
  descriptor.bytes = descriptor.rowCount * descriptor.rowBytes;
  descriptor.layoutDigest = "sha256:" + std::string(64, 'b');
  descriptor.sourceRevision = "rev-1";
  descriptor.objectIds = {"object-1", "object-2"};
  descriptor.checksum = "sha256:" + std::string(64, 'c');
  descriptor.rowsPerTokenMax = 24;
  descriptor.bytesPerTokenMax = 24 * 264;
  descriptor.hostRamBytes = descriptor.bytes;
  return descriptor;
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
  const auto plan = nativeDeepSeekEngramPlan(facts, 4, {{1, hostModule()}});
  BOOST_REQUIRE_EQUAL(plan.size(), 1u);
  const auto& spec = plan.front();
  BOOST_CHECK_EQUAL(spec.layer, 1u);
  BOOST_CHECK_EQUAL(spec.placement, "host-gather");
  BOOST_CHECK_EQUAL(spec.opType, "ndnsf.deepseek::EngramGather");
  BOOST_CHECK_EQUAL(spec.hostModuleId, "deepseek.engram.layer1");
  BOOST_CHECK_EQUAL(spec.hostModuleDigest, "sha256:" + std::string(64, 'a'));
  BOOST_CHECK_EQUAL(spec.hostModuleRows, 1000u);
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

  // host-gather without the sealed hostModule fails closed.
  const auto missing = DeepSeekV41Facts::fromJson(factsJson(true, "host-gather", false));
  BOOST_CHECK_EXCEPTION(nativeDeepSeekEngramPlan(missing, 4), std::invalid_argument,
                        [](const std::exception& error) {
                          return std::string(error.what()).find("hostModule") !=
                                 std::string::npos;
                        });
  // A module with the wrong row layout is rejected.
  BOOST_CHECK_THROW(nativeDeepSeekEngramPlan(missing, 4, {{1, hostModule("m", 256)}}),
                    std::invalid_argument);
  // tp-row-shard does not consume host modules.
  const auto rowShard = DeepSeekV41Facts::fromJson(factsJson(true, "tp-row-shard", true));
  BOOST_CHECK_EQUAL(nativeDeepSeekEngramPlan(rowShard, 4).size(), 4u);
}


BOOST_AUTO_TEST_CASE(HostGatherRemovesTheEngramInitializers)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(true, "host-gather", false));
  const auto module = hostModule();
  const auto plan = nativeDeepSeekEngramPlan(facts, 4, {{1, module}});
  const std::vector<DeepSeekV41EngramInitializer> initializers = {
    {"layer1.engram.table", 1, "table", module.rowCount * 256},
    {"layer1.engram.scale", 1, "scale", module.rowCount * 8},
    {"attn.weight", 0, "table", 123},
  };
  const auto removal = nativePlanEngramInitializerRemoval(plan, {{1, module}}, initializers);
  BOOST_CHECK_EQUAL(removal.removedNames.size(), 2u);
  BOOST_CHECK_EQUAL(removal.removedBytes, module.rowCount * (256 + 8));
  BOOST_CHECK_EQUAL(removal.preservedCount, 1u);
  BOOST_REQUIRE_EQUAL(removal.removedBytesByLayer.size(), 1u);
  BOOST_CHECK_EQUAL(removal.removedBytesByLayer.at(1), module.rowCount * (256 + 8));
  BOOST_CHECK_EQUAL(removal.removedNames.at(0), "layer1.engram.table");
  BOOST_CHECK_EQUAL(removal.removedNames.at(1), "layer1.engram.scale");

  // Missing pair, wrong sizes, duplicate names and non-host-gather plans fail.
  auto missingScale = initializers;
  missingScale.pop_back();  // keep only the table plus attn weight
  missingScale.erase(missingScale.begin() + 1);
  BOOST_CHECK_THROW(nativePlanEngramInitializerRemoval(plan, {{1, module}}, missingScale),
                    std::invalid_argument);
  auto wrongSize = initializers;
  wrongSize.at(0).byteCount = 10;
  BOOST_CHECK_THROW(nativePlanEngramInitializerRemoval(plan, {{1, module}}, wrongSize),
                    std::invalid_argument);
  auto duplicate = initializers;
  duplicate.at(2).name = "layer1.engram.table";
  BOOST_CHECK_THROW(nativePlanEngramInitializerRemoval(plan, {{1, module}}, duplicate),
                    std::invalid_argument);
  const auto rowShard = DeepSeekV41Facts::fromJson(factsJson(true, "tp-row-shard", true));
  const auto rowPlan = nativeDeepSeekEngramPlan(rowShard, 4);
  BOOST_CHECK_THROW(nativePlanEngramInitializerRemoval(rowPlan, {}, initializers),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativePlanEngramInitializerRemoval({}, {}, initializers),
                    std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(GatherNodeUsesTheC13Abi)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(true, "host-gather", false));
  const auto module = hostModule();
  const auto plan = nativeDeepSeekEngramPlan(facts, 4, {{1, module}});
  BOOST_REQUIRE_EQUAL(plan.size(), 1u);
  const auto node = nativeBuildEngramGatherNode(plan.front(), module, 1, 128);
  BOOST_CHECK_EQUAL(node.layer, 1u);
  BOOST_CHECK_EQUAL(node.domain, "ndnsf.deepseek");
  BOOST_CHECK_EQUAL(node.opType, "EngramGather");
  BOOST_CHECK_EQUAL(node.version, 1u);
  BOOST_CHECK_EQUAL(node.moduleId, module.moduleId);
  BOOST_CHECK_EQUAL(node.tableDigest, module.tableDigest);
  BOOST_REQUIRE_EQUAL(node.indicesShape.size(), 3u);
  BOOST_CHECK_EQUAL(node.indicesShape.at(0), 1);
  BOOST_CHECK_EQUAL(node.indicesShape.at(1), 128);
  BOOST_CHECK_EQUAL(node.indicesShape.at(2), 24);
  BOOST_REQUIRE_EQUAL(node.outputShape.size(), 4u);
  BOOST_CHECK_EQUAL(node.outputShape.at(2), 24);
  BOOST_CHECK_EQUAL(node.outputShape.at(3), 256);
  BOOST_CHECK_EQUAL(node.encodedBytesPerToken, 24 * (256 + 8));
  BOOST_CHECK_EQUAL(node.outputBytesPerToken, 24 * 256 * 2);
  BOOST_CHECK_EQUAL(node.nodeName, "engram_gather.layer1");

  // The node is only defined for host-gather, and the module identity must match.
  const auto rowShard = DeepSeekV41Facts::fromJson(factsJson(true, "tp-row-shard", true));
  const auto rowPlan = nativeDeepSeekEngramPlan(rowShard, 4);
  BOOST_CHECK_THROW(nativeBuildEngramGatherNode(rowPlan.front(), module, 1, 8),
                    std::invalid_argument);
  auto wrongModule = module;
  wrongModule.moduleId = "deepseek.engram.other";
  BOOST_CHECK_THROW(nativeBuildEngramGatherNode(plan.front(), wrongModule, 1, 8),
                    std::invalid_argument);
  auto smallTable = hostModule();
  smallTable.rowCount = 16;
  smallTable.bytes = smallTable.rowCount * smallTable.rowBytes;
  BOOST_CHECK_THROW(nativeBuildEngramGatherNode(plan.front(), smallTable, 1, 8),
                    std::invalid_argument);
  auto wrongSpec = plan.front();
  wrongSpec.rowsPerTokenMax = 23;
  BOOST_CHECK_THROW(nativeBuildEngramGatherNode(wrongSpec, module, 1, 8),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativeBuildEngramGatherNode(plan.front(), module, 0, 8),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
