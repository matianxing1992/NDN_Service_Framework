// Spec273 T20a (C12/B1): parallel facts v2 of the DeepSeek adapter.
//
// The v1 facts section stays byte-compatible and degree-1 only. The v2 section
// declares the real shardable axes, expert-parallel block and quantization
// multiples, and every legal degree must satisfy each axis and block rule before
// a candidate may rely on it.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"

#include <boost/test/unit_test.hpp>

#include <string>

using namespace ndnsf::di::deepseek;

namespace {

const char* V1 = R"({
  "schema":"ndnsf-di-deepseek-v41-facts-v1",
  "adapterId":"deepseek-v41",
  "modelName":"spec273-facts",
  "revision":"rev-1",
  "layerCount":2,
  "hiddenSize":64,
  "engram":{"layers":[],"layout":"none"},
  "generation":{"tokenInputName":"input_ids","vocabularySize":64,
                "eosTokenIds":[63],"positionInputPolicy":"","maxContextTokens":32},
  "nonModelInputMaxBytes":1024,
  "nonModelInputMaxTensors":8,
  "layers":[
    {"index":0,"attention":"SWA","compression":"none","engram":false,"nodes":["n0"],
     "kvProducer":null,"indexKProducer":null,"candidateMaskProducer":null,
     "indexSource":false,"candidateSource":false,"candidateConsumer":false,
     "stateSlots":[
       {"name":"layer0.window_kv","dtype":"float32","shape":[4,64],
        "validRegion":{"kind":"window","capacity":4,"ratio":0}},
       {"name":"layer0.window_cursor","dtype":"int64","shape":[1],
        "validRegion":{"kind":"count","capacity":32,"ratio":0}}]},
    {"index":1,"attention":"SWA","compression":"none","engram":false,"nodes":["n1"],
     "kvProducer":null,"indexKProducer":null,"candidateMaskProducer":null,
     "indexSource":false,"candidateSource":false,"candidateConsumer":false,
     "stateSlots":[
       {"name":"layer1.window_kv","dtype":"float32","shape":[4,64],
        "validRegion":{"kind":"window","capacity":4,"ratio":0}},
       {"name":"layer1.window_cursor","dtype":"int64","shape":[1],
        "validRegion":{"kind":"count","capacity":32,"ratio":0}}]}
  ],
  "legalWholeLayerCuts":[1]
})";

std::string
withParallel(const std::string& parallel)
{
  std::string json = V1;
  const auto schema = json.find("ndnsf-di-deepseek-v41-facts-v1");
  BOOST_REQUIRE(schema != std::string::npos);
  json.replace(schema, std::string("ndnsf-di-deepseek-v41-facts-v1").size(),
               "ndnsf-di-deepseek-v41-facts-v2");
  const auto tail = json.find("\"legalWholeLayerCuts\"");
  BOOST_REQUIRE(tail != std::string::npos);
  json.insert(tail, "\"parallel\":" + parallel + ",");
  return json;
}

std::string
validParallel(std::uint64_t queryHeads = 64,
              std::uint64_t queryBlock = 1,
              std::uint64_t experts = 384,
              std::uint64_t shardMultiple = 1,
              const std::string& degrees = "[1,2,4,8]")
{
  return std::string("{") +
    "\"shardableAxes\":[" +
    "{\"name\":\"query_heads\",\"kind\":\"query_heads\",\"extent\":" +
      std::to_string(queryHeads) + ",\"blockMultiple\":" + std::to_string(queryBlock) +
      ",\"replicable\":false,\"stateOwner\":false}," +
    "{\"name\":\"hidden\",\"kind\":\"hidden\",\"extent\":1024,\"blockMultiple\":32," +
      "\"replicable\":false,\"stateOwner\":false}," +
    "{\"name\":\"lora\",\"kind\":\"hidden\",\"extent\":128,\"blockMultiple\":1," +
      "\"replicable\":true,\"stateOwner\":false}]," +
    "\"expertParallel\":{\"count\":" + std::to_string(experts) +
      ",\"topK\":6,\"shardMultiple\":" + std::to_string(shardMultiple) + "}," +
    "\"blockMultiple\":32,\"legalDegrees\":" + degrees + "," +
    "\"engramMode\":\"host-gather\"}";
}

void
expectFailure(const std::string& json)
{
  BOOST_CHECK_THROW(DeepSeekV41Facts::fromJson(json), std::exception);
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273ParallelFacts)

BOOST_AUTO_TEST_CASE(V1FactsStayDegreeOneOnly)
{
  const auto facts = DeepSeekV41Facts::fromJson(V1);
  BOOST_CHECK(!facts.parallel.has_value());
  BOOST_CHECK_EQUAL(facts.schema, DeepSeekV41Facts::SCHEMA);
  const auto digest = facts.digest();
  BOOST_CHECK_EQUAL(digest, DeepSeekV41Facts::fromJson(V1).digest());
  BOOST_CHECK_EQUAL(digest, DeepSeekV41Facts::fromJson(facts.canonicalJson()).digest());
}

BOOST_AUTO_TEST_CASE(V2FactsDeclareParallelAxesAndChangeIdentity)
{
  const auto facts = DeepSeekV41Facts::fromJson(withParallel(validParallel()));
  BOOST_REQUIRE(facts.parallel.has_value());
  BOOST_CHECK_EQUAL(facts.parallel->shardableAxes.size(), 3u);
  BOOST_CHECK_EQUAL(facts.parallel->expertParallel.topK, 6u);
  BOOST_CHECK_EQUAL(facts.parallel->engramMode, "host-gather");
  BOOST_CHECK_EQUAL(facts.parallel->shardableAxes.at(0).blockMultiple, 1u);
  // v2 identity covers the parallel section, so it differs from v1.
  const auto v1 = DeepSeekV41Facts::fromJson(V1);
  BOOST_CHECK_NE(facts.digest(), v1.digest());
  // canonical form round-trips.
  BOOST_CHECK_EQUAL(facts.digest(),
                    DeepSeekV41Facts::fromJson(facts.canonicalJson()).digest());
}

BOOST_AUTO_TEST_CASE(SchemaAndParallelSectionMustAgree)
{
  // v1 must not carry a parallel section.
  std::string v1WithParallel = V1;
  const auto tail = v1WithParallel.find("\"legalWholeLayerCuts\"");
  BOOST_REQUIRE(tail != std::string::npos);
  v1WithParallel.insert(tail, "\"parallel\":" + validParallel() + ",");
  expectFailure(v1WithParallel);

  // v2 must carry one.
  std::string v2WithoutParallel = V1;
  const auto schema = v2WithoutParallel.find("ndnsf-di-deepseek-v41-facts-v1");
  v2WithoutParallel.replace(schema, std::string("ndnsf-di-deepseek-v41-facts-v1").size(),
                            "ndnsf-di-deepseek-v41-facts-v2");
  expectFailure(v2WithoutParallel);
}

BOOST_AUTO_TEST_CASE(DegreesMustSatisfyEveryAxisAndBlockRule)
{
  // Degree 4 divides 60 heads (15 per rank), so that document fails on the
  // degree-8 check instead; assert the failure covers the degree-8 slice.
  expectFailure(withParallel(validParallel(60)));

  // 6 index heads are not divisible by 4: an explicit degree-4 rejection.
  {
    std::string parallel = validParallel();
    const auto position = parallel.find("\"extent\":1024");
    BOOST_REQUIRE(position != std::string::npos);
    parallel.replace(position, std::string("\"extent\":1024").size(),
                     "\"extent\":\"__placeholder__\"");
    // The hidden axis above stays valid; add a non-divisible index axis instead.
    parallel.insert(parallel.find("{\"name\":\"hidden\"") - 1,
                    ",{\"name\":\"index_heads\",\"kind\":\"index_heads\","
                    "\"extent\":6,\"blockMultiple\":1,\"replicable\":false,"
                    "\"stateOwner\":false}");
    parallel.replace(parallel.find("\"__placeholder__\""),
                     std::string("\"__placeholder__\"").size(), "1024");
    expectFailure(withParallel(parallel));
  }

  // Degree 4 leaves 16 query heads per rank, below the declared block of 32.
  expectFailure(withParallel(validParallel(64, 32)));

  // Illegal degree 3 is rejected even if the axes divide it.
  expectFailure(withParallel(validParallel(64, 1, 384, 1, "[1,2,3,4]")));

  // Expert slice 384/4=96 is not a multiple of 100.
  expectFailure(withParallel(validParallel(64, 1, 384, 100)));

  // A replicable axis is exempt from division: the LoRA axis becomes 6, which
  // no tested degree divides, yet the document still parses.
  auto replicable = validParallel();
  const auto extent = replicable.find("\"extent\":128");
  BOOST_REQUIRE(extent != std::string::npos);
  replicable.replace(extent, std::string("\"extent\":128").size(), "\"extent\":6");
  const auto facts = DeepSeekV41Facts::fromJson(withParallel(replicable));
  BOOST_CHECK_EQUAL(facts.parallel->legalDegrees.size(), 4u);
}

BOOST_AUTO_TEST_CASE(ParallelFieldsAreStrict)
{
  // Unknown key inside the parallel section.
  auto unknown = validParallel();
  unknown.insert(unknown.size() - 1, ",\"unknownField\":1");
  expectFailure(withParallel(unknown));

  // Unknown Engram mode.
  auto mode = validParallel();
  const auto position = mode.find("host-gather");
  mode.replace(position, std::string("host-gather").size(), "cpu-fallback");
  expectFailure(withParallel(mode));

  // A zero shard multiple.
  expectFailure(withParallel(validParallel(64, 1, 384, 0)));
}

BOOST_AUTO_TEST_SUITE_END()
