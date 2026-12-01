// Spec273 T20b (C12/B1): DeepSeek tensor-degree declaration of one catalog.
//
// The splitter may declare `tensor_degrees` together with one artifact digest
// per rank role.  Parsing is fail-closed: absent fields mean degree 1 (the 272
// byte-compatible form), degree>1 requires facts v2 and a legal degree, and the
// digest table must cover exactly the rank roles `<base>#<rank>`.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-tp.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"

#include <boost/test/unit_test.hpp>

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace ndnsf::di;
using namespace ndnsf::di::deepseek;

namespace {

std::string
digest(char filler)
{
  return "sha256:" + std::string(64, filler);
}

std::string
factsJson(bool parallel)
{
  const std::string parallelSection = parallel
    ? R"(,"parallel":{"shardableAxes":[
         {"name":"query_heads","kind":"query_heads","extent":64,"blockMultiple":1,
          "replicable":false,"stateOwner":false},
         {"name":"hidden","kind":"hidden","extent":1024,"blockMultiple":32,
          "replicable":false,"stateOwner":false},
         {"name":"lora","kind":"hidden","extent":128,"blockMultiple":1,
          "replicable":true,"stateOwner":false}],
        "expertParallel":{"count":384,"topK":6,"shardMultiple":1},
        "blockMultiple":32,"legalDegrees":[1,2,4,8],
        "engramMode":"host-gather"})"
    : "";
  const std::string schema = parallel ? "ndnsf-di-deepseek-v41-facts-v2"
                                      : "ndnsf-di-deepseek-v41-facts-v1";
  return std::string(R"({"schema":")") + schema + R"(",
    "adapterId":"deepseek-v41","modelName":"spec273-catalog","revision":"rev-1",
    "layerCount":2,"hiddenSize":64,
    "engram":{"layers":[],"layout":"none"},
    "generation":{"tokenInputName":"input_ids","vocabularySize":64,
                  "eosTokenIds":[63],"positionInputPolicy":"","maxContextTokens":32},
    "nonModelInputMaxBytes":1024,"nonModelInputMaxTensors":8,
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
          "validRegion":{"kind":"count","capacity":32,"ratio":0}}]}],
    "legalWholeLayerCuts":[1])" + parallelSection + "}";
}

NativeJson
splitter(std::uint64_t degree, const NativeJson& artifacts)
{
  NativeJson value{{"kind", "DEEPSEEK_V41"},
                   {"roles", NativeJson::array({"/deepseek/spec273/pipeline/full"})},
                   {"tensor_degrees", degree}};
  if (!artifacts.is_null())
    value["rank_artifact_digests_by_role"] = artifacts;
  return value;
}

const std::vector<std::string> roles = {"/deepseek/spec273/pipeline/full"};

NativeJson
artifactsFor(std::uint64_t degree)
{
  NativeJson value = NativeJson::object();
  if (degree == 1) {
    value[roles.front()] = NativeJson::array({digest('a')});
    return value;
  }
  for (std::uint64_t rank = 0; rank < degree; ++rank) {
    // Each rank executes its own weight slice, so the digests must differ.
    value[roles.front() + "#" + std::to_string(rank)] =
      NativeJson::array({digest("0123456789abcdef"[rank % 16])});
  }
  return value;
}

void
expectFailure(const std::string& facts, const NativeJson& split, const std::string& message)
{
  BOOST_CHECK_EXCEPTION(nativeDeepSeekTensorDegrees(DeepSeekV41Facts::fromJson(facts), split, roles),
                        std::exception,
                        [&message](const std::exception& error) {
                          return std::string(error.what()).find(message) != std::string::npos;
                        });
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec273DeepSeekParallelCatalog)

BOOST_AUTO_TEST_CASE(AbsentDeclarationKeepsDegreeOne)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(false));
  NativeJson split{{"kind", "DEEPSEEK_V41"},
                   {"roles", NativeJson::array({roles.front()})},
                   {"facts_digest", facts.digest()}};
  const auto degrees = nativeDeepSeekTensorDegrees(facts, split, roles);
  BOOST_CHECK_EQUAL(degrees.degree, 1u);
  BOOST_CHECK(degrees.artifactDigestsByRankRole.empty());
}

BOOST_AUTO_TEST_CASE(DegreeOneAcceptsOneArtifactPerRole)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(false));
  const auto degrees = nativeDeepSeekTensorDegrees(
    facts, splitter(1, artifactsFor(1)), roles);
  BOOST_CHECK_EQUAL(degrees.degree, 1u);
  BOOST_CHECK_EQUAL(degrees.artifactDigestsByRankRole.size(), 1u);
  BOOST_CHECK_EQUAL(degrees.artifactDigestsByRankRole.at(roles.front()).size(), 1u);
}

BOOST_AUTO_TEST_CASE(LegalMultiRankDeclarationParsesRankRoles)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(true));
  for (const auto degree : {2u, 4u, 8u}) {
    const auto degrees = nativeDeepSeekTensorDegrees(
      facts, splitter(degree, artifactsFor(degree)), roles);
    BOOST_CHECK_EQUAL(degrees.degree, degree);
    BOOST_CHECK_EQUAL(degrees.artifactDigestsByRankRole.size(), degree);
    BOOST_CHECK(degrees.artifactDigestsByRankRole.count(roles.front() + "#0") == 1);
    BOOST_CHECK(degrees.artifactDigestsByRankRole.count(roles.front() + "#" +
                                                         std::to_string(degree - 1)) == 1);
  }
}

BOOST_AUTO_TEST_CASE(MultiRankRequiresFactsV2AndALegalDegree)
{
  expectFailure(factsJson(false), splitter(2, artifactsFor(2)),
                "requires deepseek facts v2");

  const auto facts = DeepSeekV41Facts::fromJson(factsJson(true));
  BOOST_CHECK_THROW(nativeDeepSeekTensorDegrees(facts, splitter(3, artifactsFor(3)), roles),
                    std::exception);

  // Degree 0 is rejected even when facts v2 is present.
  NativeJson zero{{"kind", "DEEPSEEK_V41"},
                  {"roles", NativeJson::array({roles.front()})},
                  {"tensor_degrees", std::uint64_t{0}}};
  BOOST_CHECK_THROW(nativeDeepSeekTensorDegrees(facts, zero, roles), std::exception);
}

BOOST_AUTO_TEST_CASE(RankArtifactTableMustMatchTheRankRoles)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(true));

  // Missing table.
  expectFailure(factsJson(true), splitter(2, NativeJson()), "rank_artifact_digests_by_role");

  // Missing one rank.
  auto missing = artifactsFor(2);
  missing.erase(roles.front() + "#1");
  expectFailure(factsJson(true), splitter(2, missing), "does not cover every rank role");

  // More than one artifact for a rank.
  auto extra = artifactsFor(2);
  extra[roles.front() + "#0"] = NativeJson::array({digest('a'), digest('b')});
  expectFailure(factsJson(true), splitter(2, extra), "exactly one artifact");

  // Non-digest entry.
  auto bad = artifactsFor(2);
  bad[roles.front() + "#0"] = NativeJson::array({"not-a-digest"});
  expectFailure(factsJson(true), splitter(2, bad), "non-digest artifact");

  // Two ranks may not reuse one artifact digest: each rank executes its own
  // weight slice.
  auto duplicateDigest = artifactsFor(2);
  duplicateDigest[roles.front() + "#1"] = duplicateDigest[roles.front() + "#0"];
  expectFailure(factsJson(true), splitter(2, duplicateDigest),
                "reuses one artifact digest across ranks");

  // Artifact table without the degree declaration.
  NativeJson noDegree{{"kind", "DEEPSEEK_V41"},
                      {"roles", NativeJson::array({roles.front()})},
                      {"rank_artifact_digests_by_role", artifactsFor(1)}};
  expectFailure(factsJson(true), noDegree, "requires tensor_degrees");
}


BOOST_AUTO_TEST_CASE(RankStageProjectBindsOneArtifactPerRankAndSums)
{
  const auto facts = DeepSeekV41Facts::fromJson(factsJson(true));
  const std::string base = "/deepseek/spec273/pipeline/full";
  std::map<std::string, std::string> artifacts;
  for (std::uint64_t rank = 0; rank < 4; ++rank)
    artifacts[nativeDeepSeekRankRole(base, 4, rank)] =
      "sha256:" + std::string(1, static_cast<char>('a' + rank)) + std::string(63, '0');
  NativeStepSlotSpec partial;
  partial.slotId = "hidden.partial";
  partial.dtype = "float32";
  partial.shape = {std::int64_t{4}, std::int64_t{64}};
  partial.layoutDigest = "sha256:" + std::string(64, 'f');
  partial.source = "LOCAL_STEP";
  NativeStepSlotSpec output = partial;
  output.slotId = "hidden.final";

  const auto project = nativeBuildDeepSeekRankStagePlan(
    facts, 4, base, {0, 2}, artifacts, partial, output);
  BOOST_REQUIRE_EQUAL(project.roles.size(), 4u);
  BOOST_CHECK_EQUAL(project.roles.at(0), base + "#0");
  BOOST_CHECK_EQUAL(project.roles.at(3), base + "#3");
  // Four CALL_SUBGRAPH rank steps plus the receiving SUM step.
  BOOST_REQUIRE_EQUAL(project.steps.size(), 5u);
  for (std::uint64_t rank = 0; rank < 4; ++rank) {
    const auto& step = project.steps.at(rank);
    BOOST_CHECK_EQUAL(step.operation, "CALL_SUBGRAPH");
    BOOST_CHECK_EQUAL(step.unitId, project.roles.at(rank));
    BOOST_CHECK_EQUAL(step.artifactEntry, project.roles.at(rank) + "/artifact/0");
    BOOST_CHECK_EQUAL(step.sourceLayers.first, 0u);
    BOOST_CHECK_EQUAL(step.sourceLayers.second, 2u);
    BOOST_REQUIRE_EQUAL(step.outputSlots.size(), 1u);
    BOOST_CHECK_EQUAL(step.outputSlots.front().slotId, "hidden.partial");
  }
  const auto& sum = project.steps.back();
  BOOST_CHECK_EQUAL(sum.stepId, project.roles.back() + "/sum/0");
  BOOST_CHECK_EQUAL(sum.operation, "SUM");
  BOOST_REQUIRE_EQUAL(sum.inputSlots.size(), 4u);
  std::set<std::string> inputIds;
  for (std::uint64_t rank = 0; rank < 4; ++rank) {
    // The last rank reduces its own local partial; the peers arrive remotely.
    BOOST_CHECK_EQUAL(sum.inputSlots.at(rank).source,
                      rank + 1 == 4 ? "LOCAL_STEP" : "REMOTE_STEP");
    BOOST_CHECK_EQUAL(sum.inputSlots.at(rank).producerStepId,
                      project.roles.at(rank) + "/call/0");
    BOOST_CHECK(inputIds.insert(sum.inputSlots.at(rank).slotId).second);
  }
  BOOST_CHECK_EQUAL(sum.outputSlots.front().slotId, "hidden.final");
  BOOST_REQUIRE_EQUAL(project.dependencies.size(), 3u);
  std::set<std::string> scopes;
  for (const auto& dependency : project.dependencies) {
    BOOST_CHECK_EQUAL(dependency.operationKind, "RANK_PARTIAL");
    BOOST_CHECK_EQUAL(dependency.consumerStepId, sum.stepId);
    BOOST_CHECK_EQUAL(dependency.tensors.at(0), "hidden.partial");
    BOOST_CHECK(scopes.insert(dependency.keyScope).second);
  }

  // The project is also admitted by the sealed step-plan validator: the SUM is
  // owned by a declared rank unit and every remote input has one bound edge.
  NativeExecutionPlan sealed;
  sealed.version = 2;
  sealed.serviceName = "/svc";
  sealed.modelName = "spec273-rank-stage";
  sealed.modelFamily = "deepseek-v41";
  sealed.modelFormat = "onnx";
  sealed.roles = project.roles;
  sealed.steps = project.steps;
  sealed.dependencies = project.dependencies;
  sealed.stepPlanVersion = NATIVE_STEP_PLAN_VERSION_V2;
  sealed.tensorDegree = 4;
  NativeStageLayout stage;
  stage.stageId = "stage0";
  stage.sourceRegionDigest = "sha256:" + std::string(64, 'd');
  stage.unitRoleIds = project.roles;
  sealed.stageLayout = {stage};
  BOOST_CHECK_NO_THROW(sealed.validateSteps());

  auto legacyFacts = facts;
  legacyFacts.parallel.reset();
  BOOST_CHECK_EXCEPTION(nativeBuildDeepSeekRankStagePlan(
                          legacyFacts, 4, base, {0, 2}, artifacts, partial, output),
                        std::invalid_argument, [] (const auto& error) {
                          return std::string_view(error.what()).find(
                            "rank stage requires parallel facts") != std::string_view::npos;
                        });

  // Missing rank artifact, duplicate artifact and mismatched slot names fail.
  auto incomplete = artifacts;
  incomplete.erase(base + "#3");
  BOOST_CHECK_THROW(nativeBuildDeepSeekRankStagePlan(
                      facts, 4, base, {0, 2}, incomplete, partial, output),
                    std::invalid_argument);
  auto duplicate = artifacts;
  duplicate[base + "#3"] = artifacts.at(base + "#0");
  BOOST_CHECK_THROW(nativeBuildDeepSeekRankStagePlan(
                      facts, 4, base, {0, 2}, duplicate, partial, output),
                    std::invalid_argument);
  auto sameName = output;
  sameName.slotId = partial.slotId;
  BOOST_CHECK_THROW(nativeBuildDeepSeekRankStagePlan(
                      facts, 4, base, {0, 2}, artifacts, partial, sameName),
                    std::invalid_argument);
  BOOST_CHECK_THROW(nativeBuildDeepSeekRankStagePlan(
                      facts, 4, base, {2, 1}, artifacts, partial, output),
                    std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
