// Spec273 T42 groundwork: frozen-oracle comparison over every required round.
//
// The comparison is intentionally strict: a missing/extra round, token mismatch,
// logits outside tolerance, missing state coverage or non-finite values fail with
// the first mismatching round instead of an aggregate score.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle-manifest.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle.hpp"

#include <boost/test/unit_test.hpp>

#include <cmath>
#include <functional>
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


namespace {

DeepSeekV41OracleManifest
manifest()
{
  DeepSeekV41OracleManifest value;
  value.modelRevision = "1bae0e10";
  value.tokenizerDigest = "sha256:" + std::string(64, 'a');
  value.bosPolicy = "add_bos";
  value.eosTokenIds = {151643};
  value.requiredStateSlices = {"compress_kv", "index_k"};
  value.maxRounds = 4;
  value.seed = 7;
  return value;
}

} // namespace

BOOST_AUTO_TEST_CASE(OracleManifestFreezesTheIdentity)
{
  const auto frozen = manifest();
  const auto wire = nativeOracleManifestJson(frozen);
  const auto decoded = nativeOracleManifestFromJson(wire);
  BOOST_CHECK_EQUAL(decoded.modelRevision, frozen.modelRevision);
  BOOST_CHECK_EQUAL(decoded.tokenizerDigest, frozen.tokenizerDigest);
  BOOST_CHECK_EQUAL(decoded.bosPolicy, "add_bos");
  BOOST_CHECK_EQUAL(decoded.requiredStateSlices.size(), 2u);
  BOOST_CHECK_EQUAL(nativeOracleManifestJson(decoded), wire);

  // Matching candidate identity passes; any revision/tokenizer drift fails.
  BOOST_CHECK(nativeMatchOracleCandidate(frozen, {frozen.modelRevision,
                                                  frozen.tokenizerDigest}).empty());
  BOOST_CHECK_EQUAL(nativeMatchOracleCandidate(frozen, {"other-rev",
                                                       frozen.tokenizerDigest}),
                    "ORACLE_MODEL_REVISION_MISMATCH");
  BOOST_CHECK_EQUAL(nativeMatchOracleCandidate(frozen, {frozen.modelRevision,
                                                       "sha256:" + std::string(64, 'b')}),
                    "ORACLE_TOKENIZER_DIGEST_MISMATCH");

  auto badSchema = frozen;
  badSchema.schema = "other";
  BOOST_CHECK_THROW(badSchema.validate(), std::invalid_argument);
  auto badDigest = frozen;
  badDigest.tokenizerDigest = "sha256:short";
  BOOST_CHECK_THROW(badDigest.validate(), std::invalid_argument);
  auto badBos = frozen;
  badBos.bosPolicy = "auto";
  BOOST_CHECK_THROW(badBos.validate(), std::invalid_argument);
  auto emptyEos = frozen;
  emptyEos.eosTokenIds.clear();
  BOOST_CHECK_THROW(emptyEos.validate(), std::invalid_argument);
  auto duplicateEos = frozen;
  duplicateEos.eosTokenIds = {1, 1};
  BOOST_CHECK_THROW(duplicateEos.validate(), std::invalid_argument);
  auto negativeTolerance = frozen;
  negativeTolerance.stateAbsoluteTolerance = -1.0f;
  BOOST_CHECK_THROW(negativeTolerance.validate(), std::invalid_argument);
  auto duplicateSlices = frozen;
  duplicateSlices.requiredStateSlices = {"compress_kv", "compress_kv"};
  BOOST_CHECK_THROW(duplicateSlices.validate(), std::invalid_argument);
  auto noRounds = frozen;
  noRounds.maxRounds = 0;
  BOOST_CHECK_THROW(noRounds.validate(), std::invalid_argument);

  // Unknown JSON fields are rejected instead of silently interpreted.
  std::string tampered = wire;
  const auto position = tampered.find("\"seed\"");
  BOOST_REQUIRE(position != std::string::npos);
  tampered.insert(position, "\"unknown\":1,");
  BOOST_CHECK_THROW(nativeOracleManifestFromJson(tampered), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(EmptyOrUncoveredReferencesCannotPass)
{
  // Both sides carrying no logits is not a match.
  DeepSeekV41OracleRound emptyLogits;
  emptyLogits.tokens = {1};
  emptyLogits.states["compress_kv"] = {1.0f};
  const std::vector<DeepSeekV41OracleRound> emptyReference = {emptyLogits};
  auto comparison = nativeCompareDeepSeekOracle(emptyReference, emptyReference, policy());
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("no logits") != std::string::npos);

  // A required slice missing from both sides is a failure, not a vacuous pass.
  auto required = policy();
  required.requiredStateSlices = {"compress_kv", "index_k"};
  DeepSeekV41OracleRound withState;
  withState.tokens = {1};
  withState.logits = {0.5f};
  withState.states["compress_kv"] = {1.0f};
  const std::vector<DeepSeekV41OracleRound> reference = {withState};
  comparison = nativeCompareDeepSeekOracle(reference, reference, required);
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("index_k") != std::string::npos);

  // A frozen round count that the reference does not carry is a failure.
  auto rounds = policy();
  rounds.maxRounds = 2;
  comparison = nativeCompareDeepSeekOracle(reference, reference, rounds);
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("round count") != std::string::npos);

  // Non-finite tolerances never pass.
  auto infinite = policy();
  infinite.logitsAbsoluteTolerance = std::numeric_limits<float>::infinity();
  BOOST_CHECK_THROW(nativeCompareDeepSeekOracle(reference, reference, infinite),
                    std::invalid_argument);

  // The frozen manifest rejects a non-finite tolerance as well.
  auto frozen = manifest();
  frozen.stateAbsoluteTolerance = std::numeric_limits<float>::infinity();
  BOOST_CHECK_THROW(frozen.validate(), std::invalid_argument);
}


BOOST_AUTO_TEST_CASE(CaptureParsingIsStrictAndComplete)
{
  const std::string capture = R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v1",
    "rounds":[{"tokens":[1,2],"logits":[0.25,0.5],
               "states":{"compress_kv":[1.0,2.0],"index_k":[3.0]}},
              {"tokens":[3],"logits":[0.75],"states":{"compress_kv":[4.0]}}]})";
  const auto rounds = nativeParseOracleCapture(capture);
  BOOST_REQUIRE_EQUAL(rounds.size(), 2u);
  BOOST_CHECK_EQUAL(rounds.at(0).tokens.size(), 2u);
  BOOST_CHECK_EQUAL(rounds.at(0).logits.at(1), 0.5f);
  BOOST_CHECK_EQUAL(rounds.at(0).states.at("compress_kv").size(), 2u);
  BOOST_CHECK_EQUAL(rounds.at(1).states.at("compress_kv").at(0), 4.0f);
  // The parsed capture is directly comparable with itself.
  const auto comparison = nativeCompareDeepSeekOracle(rounds, rounds, policy());
  BOOST_CHECK(comparison.matched);

  const auto invalid = [](const std::string& json) {
    BOOST_CHECK_THROW(nativeParseOracleCapture(json), std::invalid_argument);
  };
  invalid(R"({"schema":"other","rounds":[]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v1","rounds":[]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v1",
              "rounds":[{"tokens":[1],"logits":[0.5],"states":{"s":[]}}]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v1",
              "rounds":[{"tokens":[],"logits":[0.5],"states":{"s":[1.0]}}]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v1",
              "rounds":[{"tokens":[1],"logits":[],"states":{"s":[1.0]}}]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v1",
              "rounds":[{"tokens":[1],"logits":[0.5],"states":{"s":[1.0]},"extra":1}]})");
}


BOOST_AUTO_TEST_CASE(TypedCaptureCarriesStateShapes)
{
  const std::string capture = R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v2",
    "stateShapes":{"compress_kv":[2,2],"index_k":[3]},
    "rounds":[{"tokens":[1],"logits":[0.5],
               "states":{"compress_kv":[1,2,3,4],"index_k":[5,6,7]}}]})";
  const auto rounds = nativeParseOracleCaptureV2(capture);
  BOOST_REQUIRE_EQUAL(rounds.size(), 1u);
  BOOST_CHECK_EQUAL(rounds.at(0).states.at("compress_kv").size(), 4u);
  // The comparator enforces the shape lengths on both sides.
  auto shaped = policy();
  shaped.requiredStateShapes = {{"compress_kv", {2, 2}}, {"index_k", {3}}};
  BOOST_CHECK(nativeCompareDeepSeekOracle(rounds, rounds, shaped).matched);
  auto truncated = rounds;
  truncated.at(0).states["compress_kv"] = {1, 2};
  const auto comparison = nativeCompareDeepSeekOracle(rounds, truncated, shaped);
  BOOST_CHECK(!comparison.matched);
  BOOST_CHECK(comparison.reason.find("declared shape") != std::string::npos);
  auto missing = rounds;
  missing.at(0).states.erase("index_k");
  BOOST_CHECK(!nativeCompareDeepSeekOracle(rounds, missing, shaped).matched);
  // Equal element count but a different declared shape is not a match.
  auto differentShape = policy();
  differentShape.referenceStateShapes = {{"compress_kv", {2, 2}}};
  differentShape.candidateStateShapes = {{"compress_kv", {4}}};
  const auto shapeComparison = nativeCompareDeepSeekOracle(rounds, rounds, differentShape);
  BOOST_CHECK(!shapeComparison.matched);
  BOOST_CHECK(shapeComparison.reason.find("shape differs") != std::string::npos);
  const auto shapes = nativeOracleCaptureStateShapes(capture);
  BOOST_REQUIRE_EQUAL(shapes.size(), 2u);
  BOOST_CHECK(shapes.at("compress_kv") == std::vector<std::int64_t>({2, 2}));
  BOOST_CHECK(shapes.at("index_k") == std::vector<std::int64_t>({3}));

  const auto invalid = [](const std::string& json) {
    BOOST_CHECK_THROW(nativeParseOracleCaptureV2(json), std::invalid_argument);
  };
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v2",
              "stateShapes":{},
              "rounds":[{"tokens":[1],"logits":[0.5],"states":{"index_k":[1]}}]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v2",
              "stateShapes":{"compress_kv":[2,2]},
              "rounds":[{"tokens":[1],"logits":[0.5],"states":{"compress_kv":[1]}}]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v2",
              "stateShapes":{"compress_kv":[2,2]},
              "rounds":[{"tokens":[1],"logits":[0.5],"states":{"other":[1,2,3,4]}}]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v2",
              "stateShapes":{"compress_kv":[2,2]},
              "rounds":[{"tokens":[1],"logits":[0.5],"states":{}}]})");
  // A shape whose element count overflows uint64 is rejected instead of wrapping.
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v2",
              "stateShapes":{"compress_kv":[4294967296,4294967296]},
              "rounds":[{"tokens":[1],"logits":[0.5],
                         "states":{"compress_kv":[1.0]}}]})");
}


BOOST_AUTO_TEST_CASE(TypedIdentityCaptureKeepsRoleRankEpochDtypeShape)
{
  const std::string capture = R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v3",
    "stateIdentities":{
      "compress_kv":{"role":"/deepseek/pipeline/stage/0","rank":0,"epoch":3,
                     "dtype":"bfloat16","shape":[2,2]},
      "index_k":{"role":"/deepseek/pipeline/stage/0","rank":0,"epoch":3,
                 "dtype":"bfloat16","shape":[3]}},
    "rounds":[{"tokens":[1],"logits":[0.5],
               "states":{"compress_kv":[1,2,3,4],"index_k":[5,6,7]}}]})";
  const auto typed = nativeParseOracleCaptureV3(capture);
  BOOST_REQUIRE_EQUAL(typed.rounds.size(), 1u);
  BOOST_REQUIRE_EQUAL(typed.stateIdentities.size(), 2u);
  BOOST_CHECK_EQUAL(typed.stateIdentities.at("compress_kv").epoch, 3u);
  BOOST_CHECK_EQUAL(typed.stateIdentities.at("compress_kv").dtype, "bfloat16");
  BOOST_CHECK(typed.stateIdentities.at("compress_kv").shape ==
              std::vector<std::int64_t>({2, 2}));

  auto shaped = policy();
  shaped.referenceStateIdentities = typed.stateIdentities;
  shaped.candidateStateIdentities = typed.stateIdentities;
  BOOST_CHECK(nativeCompareDeepSeekOracle(typed.rounds, typed.rounds, shaped).matched);
  for (const auto& mutation : std::vector<std::function<void(DeepSeekV41OracleStateIdentity&)>>{
           [] (auto& identity) { identity.role = "/other/role"; },
           [] (auto& identity) { identity.rank = 1; },
           [] (auto& identity) { identity.epoch = 4; },
           [] (auto& identity) { identity.dtype = "float32"; },
           [] (auto& identity) { identity.shape = {4}; }}) {
    auto candidate = typed.stateIdentities;
    mutation(candidate.at("compress_kv"));
    auto policyValue = policy();
    policyValue.referenceStateIdentities = typed.stateIdentities;
    policyValue.candidateStateIdentities = candidate;
    const auto comparison = nativeCompareDeepSeekOracle(typed.rounds, typed.rounds, policyValue);
    BOOST_CHECK(!comparison.matched);
    BOOST_CHECK(comparison.reason.find("identity differs") != std::string::npos);
  }
  auto missing = policy();
  missing.referenceStateIdentities = typed.stateIdentities;
  BOOST_CHECK(!nativeCompareDeepSeekOracle(typed.rounds, typed.rounds, missing).matched);

  const auto invalid = [](const std::string& json) {
    BOOST_CHECK_THROW(nativeParseOracleCaptureV3(json), std::invalid_argument);
  };
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v3","rounds":[]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v3",
              "stateIdentities":{"compress_kv":{"role":"r","rank":0,"epoch":0,
                                                "dtype":"bfloat16","shape":[2,2]}},
              "rounds":[]})");
  invalid(R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v3",
              "stateIdentities":{"compress_kv":{"role":"r","rank":0,"epoch":0,
                                                "dtype":"bfloat16","shape":[2,2]}},
              "rounds":[{"tokens":[1],"logits":[0.5],"states":{"compress_kv":[1]}}]})");
}


BOOST_AUTO_TEST_CASE(CaptureBindsToTheFrozenManifestIdentity)
{
  const std::string capture = R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v3",
    "modelDigest":"sha256:1111111111111111111111111111111111111111111111111111111111111111",
    "sourceRevision":"deepseek-v41-flash-1017-r1",
    "stateIdentities":{
      "compress_kv":{"role":"/deepseek/pipeline/stage/0","rank":0,"epoch":3,
                     "dtype":"bfloat16","shape":[2,2]}},
    "rounds":[{"tokens":[1],"logits":[0.5],"states":{"compress_kv":[1,2,3,4]}}]})";
  const auto bound = nativeBindOracleCaptureToManifest(capture,
    "sha256:1111111111111111111111111111111111111111111111111111111111111111",
    "deepseek-v41-flash-1017-r1");
  BOOST_CHECK_EQUAL(bound.rounds.size(), 1u);
  BOOST_CHECK_EQUAL(bound.sourceRevision, "deepseek-v41-flash-1017-r1");
  BOOST_CHECK_THROW(nativeBindOracleCaptureToManifest(capture,
                      "sha256:2222222222222222222222222222222222222222222222222222222222222222",
                      "deepseek-v41-flash-1017-r1"), std::invalid_argument);
  BOOST_CHECK_THROW(nativeBindOracleCaptureToManifest(capture,
                      "sha256:1111111111111111111111111111111111111111111111111111111111111111",
                      "deepseek-v41-flash-1017-r2"), std::invalid_argument);

  // The frozen identity must be explicit; omitting it is not a wildcard.
  const std::string unbound = R"({"schema":"ndnsf-di-deepseek-v41-oracle-capture-v3",
    "stateIdentities":{
      "compress_kv":{"role":"/deepseek/pipeline/stage/0","rank":0,"epoch":3,
                     "dtype":"bfloat16","shape":[2,2]}},
    "rounds":[{"tokens":[1],"logits":[0.5],"states":{"compress_kv":[1,2,3,4]}}]})";
  BOOST_CHECK_THROW(nativeBindOracleCaptureToManifest(unbound,
                      "sha256:1111111111111111111111111111111111111111111111111111111111111111",
                      "deepseek-v41-flash-1017-r1"), std::invalid_argument);
}

BOOST_AUTO_TEST_SUITE_END()
