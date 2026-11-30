// Spec273 T22 groundwork: expert-parallel placement plan.
//
// Each rank owns a contiguous, shard-multiple-aligned expert range; degree one
// keeps the single-rank plan and a multi-rank plan requires a partial sum.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-moe-plan.hpp"

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <string>

using namespace ndnsf::di::deepseek;

namespace {

std::string
factsJson(std::uint64_t experts = 384, std::uint64_t shardMultiple = 1,
          std::uint64_t topK = 6)
{
  return std::string(R"({"schema":"ndnsf-di-deepseek-v41-facts-v2","adapterId":"deepseek-v41",
    "modelName":"spec273-moe-plan","revision":"rev-1","layerCount":2,"hiddenSize":64,
    "engram":{"layers":[],"layout":"none"},
    "generation":{"tokenInputName":"input_ids","vocabularySize":64,"eosTokenIds":[63],
                  "positionInputPolicy":"","maxContextTokens":32},
    "nonModelInputMaxBytes":1024,"nonModelInputMaxTensors":8,
    "layers":[
      {"index":0,"attention":"SWA","compression":"none","engram":false,"nodes":["n0"],
       "kvProducer":null,"indexKProducer":null,"candidateMaskProducer":null,
       "indexSource":false,"candidateSource":false,"candidateConsumer":false,
       "stateSlots":[
         {"name":"layer0.window_kv","dtype":"float32","shape":[4,64],
          "validRegion":{"kind":"window","capacity":4,"ratio":0}},
         {"name":"layer0.cursor","dtype":"int64","shape":[1],
          "validRegion":{"kind":"count","capacity":32,"ratio":0}}]},
      {"index":1,"attention":"SWA","compression":"none","engram":false,"nodes":["n1"],
       "kvProducer":null,"indexKProducer":null,"candidateMaskProducer":null,
       "indexSource":false,"candidateSource":false,"candidateConsumer":false,
       "stateSlots":[
         {"name":"layer1.window_kv","dtype":"float32","shape":[4,64],
          "validRegion":{"kind":"window","capacity":4,"ratio":0}},
         {"name":"layer1.cursor","dtype":"int64","shape":[1],
          "validRegion":{"kind":"count","capacity":32,"ratio":0}}]}],
    "legalWholeLayerCuts":[1],
    "parallel":{"shardableAxes":[
        {"name":"hidden","kind":"hidden","extent":64,"blockMultiple":1,
         "replicable":false,"stateOwner":false}],
      "expertParallel":{"count":)") + std::to_string(experts) +
    R"(,"topK":)" + std::to_string(topK) +
    R"(,"shardMultiple":)" + std::to_string(shardMultiple) + R"(},
      "blockMultiple":32,"legalDegrees":[1,2,4,8],"engramMode":"none"}})";
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273DeepSeekMoePlan)

BOOST_AUTO_TEST_CASE(ExpertRangesCoverTheDegreeExactly)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson());
  for (const auto degree : {1u, 2u, 4u, 8u}) {
    const auto plan = nativeDeepSeekMoePlan(facts, degree);
    BOOST_REQUIRE_EQUAL(plan.shards.size(), degree);
    BOOST_CHECK_EQUAL(plan.expertCount, 384u);
    BOOST_CHECK_EQUAL(plan.topK, 6u);
    BOOST_CHECK_EQUAL(plan.partialSumRequired, degree > 1);
    BOOST_CHECK(plan.sharedExpertReplicated);
    std::uint64_t next = 0;
    for (const auto& shard : plan.shards) {
      BOOST_CHECK_EQUAL(shard.expertBegin, next);
      BOOST_CHECK_EQUAL(shard.expertEnd - shard.expertBegin, 384u / degree);
      BOOST_CHECK_EQUAL((shard.expertEnd - shard.expertBegin) % plan.shardMultiple, 0u);
      next = shard.expertEnd;
    }
    BOOST_CHECK_EQUAL(next, 384u);
  }
}

BOOST_AUTO_TEST_CASE(InvalidExpertGeometryIsRejected)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson());
  BOOST_CHECK_THROW(nativeDeepSeekMoePlan(facts, 3), std::invalid_argument);
  // A shard multiple that does not divide the per-rank expert count is refused
  // by the facts parser itself, before any plan exists.
  BOOST_CHECK_THROW(DeepSeekV41Facts::fromJson(factsJson(384, 50)),
                    std::invalid_argument);
  // Degree one with a valid geometry keeps a single shard.
  const auto single = nativeDeepSeekMoePlan(facts, 1);
  BOOST_REQUIRE_EQUAL(single.shards.size(), 1u);
  BOOST_CHECK_EQUAL(single.shards.front().expertEnd, 384u);
  BOOST_CHECK(!single.partialSumRequired);
}


BOOST_AUTO_TEST_CASE(SharedExpertIsCountedOnceInTheReduction)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson());
  const auto plan = nativeDeepSeekMoePlan(facts, 4);
  std::vector<DeepSeekV41MoeContribution> contributions;
  for (std::uint64_t rank = 0; rank < 4; ++rank)
    contributions.push_back(DeepSeekV41MoeContribution{rank, true, rank + 1 == 4});
  BOOST_CHECK_NO_THROW(nativeValidateMoePartialContributions(plan, contributions));

  auto wrongOwner = contributions;
  wrongOwner.at(0).sharedExpert = true;
  wrongOwner.at(3).sharedExpert = false;
  BOOST_CHECK_THROW(nativeValidateMoePartialContributions(plan, wrongOwner),
                    std::invalid_argument);
  auto doubleCounted = contributions;
  doubleCounted.at(2).sharedExpert = true;
  BOOST_CHECK_THROW(nativeValidateMoePartialContributions(plan, doubleCounted),
                    std::invalid_argument);
  auto missingRank = contributions;
  missingRank.pop_back();
  BOOST_CHECK_THROW(nativeValidateMoePartialContributions(plan, missingRank),
                    std::invalid_argument);
  auto duplicate = contributions;
  duplicate.at(1).rank = 0;
  BOOST_CHECK_THROW(nativeValidateMoePartialContributions(plan, duplicate),
                    std::invalid_argument);
  auto noExperts = contributions;
  noExperts.at(0).routedExperts = false;
  BOOST_CHECK_THROW(nativeValidateMoePartialContributions(plan, noExperts),
                    std::invalid_argument);
  auto outOfRange = contributions;
  outOfRange.at(0).rank = 9;
  BOOST_CHECK_THROW(nativeValidateMoePartialContributions(plan, outOfRange),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
