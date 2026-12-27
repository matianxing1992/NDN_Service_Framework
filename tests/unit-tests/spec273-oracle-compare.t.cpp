// Spec273 T42 groundwork: frozen-oracle comparison over every required round.
//
// The comparison is intentionally strict: a missing/extra round, token mismatch,
// logits outside tolerance, missing state coverage or non-finite values fail with
// the first mismatching round instead of an aggregate score.

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle-manifest.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/gguf-capture-blocks.hpp"
#include "tests/fixtures/owned-test-process.hpp"
#include "tests/fixtures/test-resource-paths.hpp"

#include <boost/test/unit_test.hpp>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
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

// Each row encodes its absolute position, so repeated prefix rows cannot be
// mistaken for a single decode row. These records exercise the comparator only.
class PrefixCaptures
{
public:
  using Json = ndnsf::di::NativeJson;
  using Path = std::filesystem::path;

  PrefixCaptures()
  {
    auto pattern = ndnsf::test::makeTestScratchTemplate("gguf-prefix");
    if (!::mkdtemp(pattern.data()))
      throw std::runtime_error("cannot create prefix capture directory");
    root = pattern;
  }

  ~PrefixCaptures()
  {
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
  }

  PrefixCaptures(const PrefixCaptures&) = delete;
  PrefixCaptures& operator=(const PrefixCaptures&) = delete;

  void
  save(const Path& name, const Json& value) const
  {
    std::filesystem::create_directories((root / name).parent_path());
    std::ofstream out(root / name);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out << value;
    out.close();
  }

  void
  prepare(std::size_t length, bool full)
  {
    const std::vector<std::int64_t> prompt(length, 0);
    const std::vector<std::int64_t> generated{1, 0, 2};
    const auto digest = "sha256:" + std::string(64, 'a');
    const std::string revision(40, 'd');
    const Json workload{{"cut", 1}, {"context", 256}, {"promptTokens", prompt},
                        {"eosToken", 2}, {"maxNewTokens", 3}};
    auto frozen = workload;
    frozen.update(Json{
      {"schema", "ndnsf-di-gguf-pp-oracle-v1"}, {"vocabularySize", 3},
      {"hiddenSize", 2}, {"layerCount", 2}, {"minNewTokens", 3}, {"modelDigest", digest},
      {"sourceRevision", revision}, {"tokenizerDigest", digest},
      {"stateAbsoluteTolerance", 1e-3}, {"logitsAbsoluteTolerance", 1e-3},
      {"participants", {{{"provider", "/A"}, {"artifactDigest", digest}},
                        {{"provider", "/B"}, {"artifactDigest", digest}}}},
      {"layerOracle", {{"expertCount", 2}, {"topK", 1}, {"engramHeads", 1},
                       {"engramHeadWidth", 1}, {"engramLayers", {0}}, {"engramRowCount", 512},
                       {"routeWeightAbsoluteTolerance", 1e-4},
                       {"sharedExpertAbsoluteTolerance", 1e-4},
                       {"engramRowsAbsoluteTolerance", 1e-4},
                       {"engramOutputAbsoluteTolerance", 1e-4}}}});
    if (full)
      frozen["referenceMode"] = "full-prefix";
    save("policy", frozen);
    save("final", {{"schema", "NDNSF-DI-FINAL-V1"}, {"finishReason", "eos"},
                   {"tokenIds", generated}});
    auto prefix = prompt;
    for (std::size_t epoch = 0; epoch < generated.size(); ++epoch) {
      const auto token = generated[epoch];
      const auto rows = epoch == 0 ? length : 1;
      const auto refRows = full ? prefix.size() : rows;
      const auto refEpoch = full ? 0 : epoch;
      const auto file = "epoch-" + std::to_string(refEpoch) + ".json";
      const auto ref = full ? Path("ref") / ("prefix-" + std::to_string(epoch)) : Path("ref");
      auto completion = workload;
      completion["generatedTokens"] = generated;
      if (full) {
        completion["promptTokens"] = prefix;
        completion["generatedTokens"] = {token};
        completion["maxNewTokens"] = 1;
      }
      if (full || epoch == 0)
        save(ref / "complete.json", completion);

      std::vector<float> scores(3);
      scores[token] = 1;
      if (epoch == 2)
        scores[0] = 0.9995f;
      Json ids, states, cuts = Json::array(), layers;
      const auto values = [&](std::size_t n, std::size_t width) {
        std::vector<int> result;
        for (auto i = prefix.size() - n; i < prefix.size(); ++i)
          result.insert(result.end(), width, i);
        return result;
      };
      for (const auto hidden : {true, false}) {
        const auto name = hidden ? "h.1" : "pre_mix.1";
        const auto width = hidden ? 8 : 4;
        const auto shape = [hidden](std::size_t n) {
          return hidden ? Json{n, 4, 2} : Json{n, 4};
        };
        ids[name] = {{"role", "Stage0"}, {"rank", 0}, {"epoch", refEpoch},
                     {"dtype", "float32"}, {"shape", shape(refRows)}};
        states[name] = values(refRows, width);
        cuts.push_back({{"inputName", name}, {"elementType", "float32"},
                        {"shape", shape(rows)}, {"values", values(rows, width)}});
      }
      save(ref / file, {{"schema", "ndnsf-di-deepseek-v41-oracle-capture-v3"},
                        {"modelDigest", digest}, {"sourceRevision", revision},
                        {"stateIdentities", ids},
                        {"rounds", {{{"tokens", {token}}, {"logits", scores},
                                     {"states", states}}}}});
      for (int stage : {0, 1}) {
        Json local;
        const auto add = [&](std::string name, Json shape, std::size_t stride,
                             const char* type, bool route = false) {
          const auto make = [&](std::size_t n) {
            shape[0] = n;
            auto data = values(n, stride);
            if (route) {
              for (auto& id : data)
                id %= 2;
            }
            return Json{{"dtype", type}, {"shape", shape}, {"values", data}};
          };
          local[name] = make(rows);
          layers[name] = make(refRows);
        };
        const auto suffix = "-" + std::to_string(stage);
        add("ffn_moe_topk" + suffix, {0, 1}, 1, "int32", true);
        add("ffn_moe_weights_scaled" + suffix, {0, 1}, 1, "float32");
        add("ffn_shexp" + suffix, {0, 2}, 2, "float32");
        if (stage == 0) {
          add("engram_ids-0", {0, 1}, 1, "int32");
          add("engram_rows-0", {0, 1, 1}, 1, "float32");
          add("engram_out-0", {0, 4, 2}, 8, "float32");
        }
        Json gguf{{"modelDigest", digest}, {"tokenizerDigest", digest},
                  {"artifactDigest", digest}, {"layerBegin", stage}, {"layerEnd", stage + 1},
                  {"layerTensors", local}};
        gguf[stage ? "receivedDataName" : "publishedDataName"] = "/A/cut/" + std::to_string(epoch);
        if (stage)
          gguf["sampledToken"] = token;
        const Json logits = {{{"inputName", "logits"}, {"elementType", "float32"},
                              {"shape", {1, 1, 3}}, {"values", scores}}};
        Json record{{"requestId", "/R"}, {"role", stage ? "Stage1" : "Stage0"},
                    {"attemptEpoch", 1}, {"inferenceEpoch", epoch}, {"planDigest", digest},
                    {"generationId", "generation"}, {"streamEpoch", 1}, {"positionDigest", digest},
                    {"providerBootId", stage ? "boot-b" : "boot-a"},
                    {"transitionKind", epoch ? "DECODE" : "PREFILL"},
                    {"logicalPrefixTokenCount", prefix.size()}, {"logicalPrefixDigest",
                      ndnsf::di::nativeGenerationStatePrefixDigest(prefix, length, digest)},
                    {"gguf", gguf}, {"logits", stage ? logits : cuts}};
        save(Path(stage ? "right" : "left") / (std::to_string(epoch) + ".json"),
             {{"schema", "ndnsf-di-kv-complete-v1"}, {"provider", stage ? "/B" : "/A"},
              {"record", record}});
      }
      save(ref / "layers" / file, {{"schema", "ndnsf-di-gguf-layer-oracle-v1"},
                                   {"modelDigest", digest}, {"sourceRevision", revision},
                                   {"epoch", refEpoch}, {"tensors", layers}});
      prefix.push_back(token);
    }
  }

  // Encode the same reference tensors as the existing JSON fixture, including
  // their absolute positions. The new command receives no stage or final files.
  void
  writeReference(const Path& directory, std::size_t epoch,
                 const std::string& field = {}, const Json& value = {}) const
  {
    const bool fresh = directory != "incremental";
    const auto source = fresh ? Path("ref") / directory.filename() : Path("ref");
    const auto name = "epoch-" + std::to_string(epoch);
    std::ifstream input(root / source / (name + ".json"));
    std::ifstream layers(root / source / "layers" / (name + ".json"));
    auto capture = Json::parse(input);
    capture["epoch"] = epoch;
    capture["tensors"] = Json::parse(layers).at("tensors");
    if (!field.empty())
      capture.at(Json::json_pointer(field)) = value;

    ndnsf::di::GgufBlockWriter writer;
    const auto append = [&](const std::string& key, const Json& shape, const auto& data) {
      using Element = typename std::decay_t<decltype(data)>::value_type;
      writer.appendBytes(key, std::is_same_v<Element, float> ? "float32" : "int32",
                         shape.get<std::vector<std::int64_t>>(), data.data(),
                         data.size() * sizeof(Element));
    };
    for (const auto& item : capture.at("tensors").items()) {
      const auto& tensor = item.value();
      if (tensor.at("dtype") == "int32")
        append(item.key(), tensor.at("shape"),
               tensor.at("values").get<std::vector<std::int32_t>>());
      else
        append(item.key(), tensor.at("shape"), tensor.at("values").get<std::vector<float>>());
    }
    const auto& round = capture.at("rounds")[0];
    const auto& identities = capture.at("stateIdentities");
    for (const auto& item : identities.items()) {
      append(item.key(), item.value().at("shape"),
             round.at("states").at(item.key()).get<std::vector<float>>());
    }
    append("logits", Json{1, 1, 3}, round.at("logits").get<std::vector<float>>());
    const Json document{{"schema", "ndnsf-di-gguf-reference-blocks-v1"},
                        {"modelDigest", capture.at("modelDigest")},
                        {"sourceRevision", capture.at("sourceRevision")},
                        {"epoch", capture.at("epoch")}, {"token", round.at("tokens")[0]},
                        {"stateIdentities", identities}};
    const auto path = root / directory / (name + ".ggcap");
    std::filesystem::remove(path);
    writer.publish(path, document, 256ULL << 20);
  }

  void
  prepareBlockReferences(std::size_t length)
  {
    references = true;
    prepare(length, true);
    prepare(length, false);
    std::ifstream input(root / "policy");
    auto frozen = Json::parse(input);
    frozen["positionPolicyDigest"] = frozen.at("modelDigest");
    frozen["captureFormat"] = "blocks-v1";
    save("policy", frozen);
    const auto completion = [&](const Path& source, const Path& destination) {
      std::ifstream in(root / source / "complete.json");
      auto record = Json::parse(in);
      record["llamaContext"] = 256;
      save(destination / "complete.json", record);
    };
    completion("ref", "incremental");
    for (std::size_t i = 0; i < 3; ++i) {
      const auto dir = "prefix-" + std::to_string(i);
      completion(Path("ref") / dir, Path("reference") / dir);
      writeReference("incremental", i);
      writeReference(Path("reference") / dir, 0);
    }
  }

  void
  check(const std::string& label, bool valid, int matched = -1,
        const std::string& reason = {}) const
  {
    const auto* prefix = std::getenv("NDNSF_TEST_RUNTIME_PREFIX");
    const auto exe = prefix ? Path(prefix) / "bin/ndnsf-di-gguf-compare"
                            : ndnsf::test::testBinaryPath("ndnsf-di-gguf-compare");
    BOOST_REQUIRE(exe.is_absolute());
    const auto output = root / label;
    const std::vector<std::string> arguments = references
      ? std::vector<std::string>{exe, "--references", root / "policy", root / "incremental",
                                 root / "reference"}
      : std::vector<std::string>{exe, root / "policy", root / "ref", root / "left",
                                 root / "right", root / "final", "/R"};
    const auto status = ndn_service_framework::test::runOwnedTestProcess(
      exe, arguments, {}, std::chrono::seconds(10), output);
    std::ifstream in(output);
    const std::string text{std::istreambuf_iterator<char>(in), {}};
    BOOST_TEST_MESSAGE(label << " exit=" << status << " " << text);
    BOOST_REQUIRE_EQUAL(status, valid ? 0 : 1);
    if (!reason.empty())
      BOOST_CHECK_MESSAGE(text.find(reason) != text.npos, text);
    if (matched >= 0) {
      const auto result = Json::parse(text);
      if (references) {
        BOOST_CHECK(result.at("comparison") == "references");
        BOOST_CHECK(!result.contains("requestId"));
        BOOST_CHECK(result.at("policyDigest").get<std::string>().rfind("sha256:", 0) == 0);
      }
      BOOST_CHECK(result.at("matched") == valid);
      BOOST_CHECK(result.at("matchedEpochs") == matched);
    }
  }

  void
  checkPrefixInventory() const
  {
    const auto middle = root / "ref/prefix-1";
    const auto moved = root / "missing";
    std::filesystem::rename(middle, moved);
    check("missing-prefix", false, -1, "expected a regular reference directory");
    std::filesystem::create_directory_symlink(moved, middle);
    check("redirected-prefix", false, -1, "expected a regular reference directory");
    std::filesystem::remove(middle);
    std::filesystem::rename(moved, middle);
    save("ref/extra.json", Json::object());
    check("extra-entry", false, -1, "unexpected reference entry");
    std::filesystem::remove(root / "ref/extra.json");

    std::filesystem::rename(root / "left/2.json", root / "left-last");
    std::filesystem::rename(root / "right/2.json", root / "right-last");
    reject("early-delivery", "final", "/tokenIds", {1, 0}, 2, "Requester stopped before");
    std::filesystem::rename(root / "left-last", root / "left/2.json");
    std::filesystem::rename(root / "right-last", root / "right/2.json");

    // A single EOS with no later prefixes must fail the three-round coverage check.
    std::filesystem::rename(middle, moved);
    std::filesystem::rename(root / "ref/prefix-2", root / "last");
    reject("early-eos", "ref/prefix-0/complete.json", "/generatedTokens", {2},
           -1, "reference did not cover the required decode epochs");
    std::filesystem::rename(moved, middle);
    std::filesystem::rename(root / "last", root / "ref/prefix-2");
  }

  void
  reject(const std::string& label, const Path& path, const std::string& field, const Json& value,
         int matched = -1, const std::string& reason = {}) const
  {
    std::ifstream in(root / path);
    const auto original = Json::parse(in);
    auto edited = original;
    edited.at(Json::json_pointer(field)) = value;
    save(path, edited);
    check(label, false, matched, reason);
    save(path, original);
  }

  Path root;
  bool references = false;
};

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

BOOST_AUTO_TEST_CASE(PromptLengthAndDecodeRoundsHaveSeparateBounds)
{
  for (const auto n : {1, 32, 33, 127, 128, 129, 254}) {
    PrefixCaptures capture;
    capture.prepare(n, false);
    capture.check("incremental-" + std::to_string(n), true, 3);
  }
  PrefixCaptures overflow;
  overflow.prepare(255, false);
  overflow.check("context-overflow", false, -1, "oracle workload exceeds context");
}

BOOST_AUTO_TEST_CASE(FullPrefixRechecksEarlierAndNewRowsOnBothStages)
{
  PrefixCaptures capture;
  capture.prepare(127, true);
  capture.check("full-127-128-129", true, 3);
  const auto layer = "ref/prefix-2/layers/epoch-0.json";
  const auto state = "ref/prefix-2/epoch-0.json";
  capture.reject("first-expert", layer, "/tensors/ffn_moe_topk-0/values/0", 1, 2);
  capture.reject("middle-weight", layer, "/tensors/ffn_moe_weights_scaled-1/values/63", 0, 2);
  capture.reject("previous-shared", layer, "/tensors/ffn_shexp-1/values/255", 1, 2);
  capture.reject("last-index", layer, "/tensors/engram_ids-0/values/128", 0, 2);
  capture.reject("middle-table", layer, "/tensors/engram_rows-0/values/66", 0, 2);
  capture.reject("first-engram", layer, "/tensors/engram_out-0/values/0", 1, 2);
  capture.reject("early-hidden", state, "/rounds/0/states/h.1/0", 1, 2);
  capture.reject("previous-mix", state, "/rounds/0/states/pre_mix.1/511", 0, 2);
  capture.reject("last-hidden", state, "/rounds/0/states/h.1/1031", 0, 2);
  capture.reject("nonwinning-score", state, "/rounds/0/logits/1", 0.01, 2);
  capture.reject("incomplete-layer", layer, "/tensors/ffn_shexp-1/values", {0, 1});
  capture.reject("wrong-row-count", layer, "/tensors/ffn_moe_topk-0/shape/0", 128);
  capture.reject("wrong-prefill", "ref/prefix-1/complete.json", "/promptTokens/0", 1);
  capture.reject("wrong-suffix", "ref/prefix-2/complete.json", "/promptTokens/127", 0);
  capture.reject("wrong-epoch", state, "/stateIdentities/h.1/epoch", 2, 2);
  capture.reject("fractional-epoch", state, "/stateIdentities/h.1/epoch", 0.5,
                 2, "invalid state rank or epoch");
  capture.reject("fractional-rank", state, "/stateIdentities/h.1/rank", 0.5,
                 2, "invalid state rank or epoch");
  capture.reject("wrong-lineage", "left/1.json", "/record/logicalPrefixTokenCount",
                 127, 1, "cross-role lineage differs");
  capture.reject("wrong-stage", "right/2.json", "/record/gguf/layerBegin",
                 0, 2, "stage boundary differs");
  capture.reject("fractional-layer", "policy", "/layerOracle/engramLayers/0", 0.5,
                 0, "invalid engram layer index");
  capture.reject("unknown-mode", "policy", "/referenceMode", "incomplete");
  capture.reject("decode-overflow", "policy", "/maxNewTokens", 33,
                 -1, "invalid frozen value: maxNewTokens");
  // A tie within tolerance still changes the greedy choice from 2 to 0.
  capture.reject("reference-tie", state, "/rounds/0/logits", {1.0, 0.0, 1.0},
                 2, "reference greedy token");
  capture.reject("candidate-tie", "right/2.json", "/record/logits/0/values",
                 {1.0, 0.0, 1.0}, 2, "candidate greedy token");
  capture.reject("wrong-finish", "final", "/finishReason", "max_tokens",
                 3, "Requester stopping condition");
  capture.checkPrefixInventory();
  capture.check("original-after-rejections", true, 3);
}

BOOST_AUTO_TEST_CASE(LaterRequesterDisagreementDoesNotHideAnEarlierDifference)
{
  PrefixCaptures capture;
  capture.prepare(127, true);
  capture.save("final", {{"schema", "NDNSF-DI-FINAL-V1"}, {"finishReason", "max_tokens"},
                         {"tokenIds", {1, 0, 0}}});
  capture.check("last-delivery", false, 2, "Requester token differs");
  capture.reject("earlier-score", "right/0.json", "/record/logits/0/values/2",
                 0.01, 0, "logit 2 is outside tolerance");
  capture.reject("earlier-stage", "right/1.json", "/record/gguf/layerBegin",
                 0, 1, "stage boundary differs");
}

BOOST_AUTO_TEST_CASE(ReferencePairComparesUnsplitIncrementalAgainstFullPrefix)
{
  PrefixCaptures capture;
  capture.prepareBlockReferences(127);
  capture.check("references-match", true, 3);
  capture.reject("references-tokenizer", "policy", "/tokenizerDigest", "sha256:short",
                 -1, "invalid tokenizer digest");
  capture.reject("references-boolean", "policy", "/logitsAbsoluteTolerance", true,
                 -1, "invalid tolerance");
  capture.reject("references-negative", "policy", "/stateAbsoluteTolerance", -1e-100,
                 -1, "invalid tolerance");
  capture.reject("references-layer-boolean", "policy",
                 "/layerOracle/routeWeightAbsoluteTolerance", false, 0, "invalid tolerance");
}

BOOST_AUTO_TEST_CASE(ReferencePairRechecksHistoryAndTheLastScore)
{
  PrefixCaptures capture;
  capture.prepareBlockReferences(127);
  const auto fresh = "reference/prefix-2";
  capture.writeReference(fresh, 0, "/tensors/engram_ids-0/values/0", 1);
  capture.check("references-history", false, 2, "layer integer differs: engram_ids-0 at 0");
  capture.writeReference(fresh, 0);
  // The error is below 0.001, but the tie changes the greedy choice to token 0.
  capture.writeReference("incremental", 2, "/rounds/0/logits/0", 1.0);
  capture.check("references-tie", false, 2, "incremental greedy token differs");
  capture.writeReference("incremental", 2, "/rounds/0/logits/2", 1.002);
  capture.check("references-score", false, 2, "logit 2 is outside tolerance");
  capture.writeReference("incremental", 2);
  capture.check("references-restored", true, 3);
}

BOOST_AUTO_TEST_CASE(ReferencePairRejectsIdentityAndIncompleteEvidence)
{
  PrefixCaptures capture;
  capture.prepareBlockReferences(127);
  const auto fresh = "reference/prefix-2";
  capture.writeReference(fresh, 0, "/epoch", 1);
  capture.check("references-block-epoch", false, 2, "reference block identity differs");
  capture.writeReference(fresh, 0, "/stateIdentities/h.1/rank", 1);
  capture.check("references-rank", false, 2, "invalid frozen value: rank");
  capture.writeReference(fresh, 0, "/stateIdentities/h.1/epoch", 1);
  capture.check("references-epoch", false, 2, "reference state identity differs");
  capture.writeReference(fresh, 0);
  capture.reject("references-prompt", "incremental/complete.json", "/promptTokens/0", 1,
                 -1, "reference completion does not match");
  capture.reject("references-token", "reference/prefix-2/complete.json", "/generatedTokens/0",
                 0, 2, "reference block token differs from its completion");
  capture.reject("references-context", "reference/prefix-1/complete.json", "/llamaContext",
                 512, 1, "reference allocated contexts differ");
  capture.reject("references-prefix", "reference/prefix-2/complete.json", "/promptTokens/127",
                 0, 2, "full-prefix reference completion does not match");
  capture.save("incremental/extra.json", PrefixCaptures::Json::object());
  capture.check("references-extra", false, -1, "unexpected reference entry");
  std::filesystem::remove(capture.root / "incremental/extra.json");
  const auto last = capture.root / fresh / "complete.json";
  std::filesystem::rename(last, capture.root / "missing-complete");
  capture.check("references-missing", false, 2, "incomplete reference directory");
  capture.writeReference("incremental", 1, "/rounds/0/logits/0", 1.01);
  capture.check("references-earlier", false, 1, "logit 0 is outside tolerance");
  std::filesystem::rename(capture.root / "missing-complete", last);
  const auto lastChunk = capture.root / "incremental/epoch-2.ggcap";
  std::filesystem::rename(lastChunk, capture.root / "missing-chunk");
  capture.check("references-earlier-b", false, 1, "logit 0 is outside tolerance");
  capture.writeReference("incremental", 1);
  capture.check("references-missing-b", false, 2, "GGUF capture open failed");
  std::filesystem::rename(capture.root / "missing-chunk", lastChunk);
  capture.check("references-recovered", true, 3);
}

BOOST_AUTO_TEST_CASE(BlockCaptureChecksTheFrozenVocabularyBeforeOpeningEpochs)
{
  PrefixCaptures fixture;
  fixture.prepare(127, true);
  std::ifstream input(fixture.root / "policy");
  auto policy = PrefixCaptures::Json::parse(input);
  policy["captureFormat"] = "blocks-v1";
  policy["layerCount"] = 40;
  policy["vocabularySize"] = 129279;
  fixture.save("policy", policy);
  fixture.check("short-vocabulary", false, -1, "requires the full vocabulary");
}

BOOST_AUTO_TEST_CASE(BlockCaptureSpansPhysicalChunksAndChargesTheWholeFile)
{
  using namespace ndnsf::di;
  PrefixCaptures files;
  const auto path = files.root / "epoch.ggcap";
  const NativeJson doc{{"epoch", 0}};
  GgufBlockWriter writer;
  std::vector<std::int32_t> table(129);
  for (std::size_t i = 0; i < table.size(); ++i)
    table[i] = static_cast<std::int32_t>(i);
  writer.appendBytes("table", "int32", {129, 1}, table.data(), table.size() * 4);
  // Nine rows at the largest permitted width exceed the old 32 MiB budget.
  writer.append("large", "float32", {9, 1 << 20},
    [&](std::size_t first, std::size_t rows, void* dst, std::size_t bytes) {
      BOOST_REQUIRE_EQUAL(rows, 1u);
      BOOST_REQUIRE_EQUAL(bytes, 4U << 20);
      std::memset(dst, 0, bytes);
      const float sentinel = first + 1;
      std::memcpy(static_cast<char*>(dst) + bytes - 4, &sentinel, 4);
    });
  BOOST_CHECK(!std::filesystem::exists(path));
  BOOST_CHECK_THROW(writer.publish(path, doc, 32ULL << 20), std::runtime_error);
  BOOST_CHECK(!std::filesystem::exists(path));
  const auto bytes = writer.publish(path, doc, 40ULL << 20);
  BOOST_CHECK_GT(bytes, (36ULL << 20) + table.size() * 4);
  BOOST_CHECK_EQUAL(bytes, std::filesystem::file_size(path));
  BOOST_CHECK(std::filesystem::status(path).permissions() ==
              (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
  GgufBlockReader capture(path);
  BOOST_CHECK_EQUAL(capture.size(), bytes);
  BOOST_CHECK(capture.document() == doc);
  BOOST_CHECK_EQUAL(capture.tensors().size(), 2u);
  const auto span = capture.readRows("table", 31, 98);
  BOOST_REQUIRE_EQUAL(span.size(), 98 * 4);
  BOOST_CHECK_EQUAL(std::memcmp(span.data(), table.data() + 31, span.size()), 0);
  auto row = capture.readRows("large", 8, 1);
  const float nine = 9;
  BOOST_CHECK_EQUAL(std::memcmp(row.data() + row.size() - 4, &nine, 4), 0);
  BOOST_CHECK_THROW(capture.readRows("large", 0, 2), std::exception);
  BOOST_CHECK_THROW(capture.readRows("table", 128, 2), std::exception);
  BOOST_CHECK_THROW(capture.readRows("table", 0, 0), std::exception);
  BOOST_CHECK_THROW(capture.readRows("absent", 0, 1), std::exception);
  BOOST_TEST_MESSAGE("block capture bytes=" << bytes);
  std::fstream file(path, std::ios::binary | std::ios::out | std::ios::in);
  file.seekp(-1, std::ios::end);
  file.put(0);
  file.close();
  BOOST_REQUIRE(file.good());
  BOOST_CHECK_THROW(capture.readRows("large", 8, 1), std::runtime_error);
  BOOST_CHECK_THROW(GgufBlockReader{path}, std::runtime_error);
}

BOOST_AUTO_TEST_CASE(BlockCaptureCannotPublishAPartialTensor)
{
  using namespace ndnsf::di;
  PrefixCaptures files;
  const auto path = files.root / "epoch.ggcap";
  const NativeJson doc{{"epoch", 0}};
  const std::int32_t first = 1;
  GgufBlockWriter writer;
  BOOST_CHECK_THROW(writer.publish(path, doc, 4096), std::runtime_error);
  writer.appendBytes("first", "int32", {1, 1}, &first, 4);
  BOOST_CHECK_THROW(writer.append("second", "float32", {33, 2},
    [](std::size_t start, std::size_t, void* dst, std::size_t count) {
      if (start)
        throw std::runtime_error("interrupted second chunk");
      std::memset(dst, 0, count);
    }), std::runtime_error);
  BOOST_CHECK_THROW(writer.publish(path, doc, 4096), std::runtime_error);
  BOOST_CHECK(!std::filesystem::exists(path));
  GgufBlockWriter shortFill;
  BOOST_CHECK_THROW(shortFill.append("gap", "float32", {1, 2},
    [](std::size_t, std::size_t, void* dst, std::size_t) {
      std::memset(dst, 0, 4);
    }), std::runtime_error);
  BOOST_CHECK_THROW(shortFill.publish(path, doc, 4096), std::runtime_error);
  GgufBlockWriter duplicate;
  duplicate.appendBytes("ids", "int32", {1, 1}, &first, 4);
  BOOST_CHECK_THROW(duplicate.appendBytes("ids", "int32", {1, 1}, &first, 4), std::exception);
  BOOST_CHECK_THROW(duplicate.publish(path, doc, 4096), std::runtime_error);
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const std::int32_t negative = -1;
  BOOST_CHECK_THROW(GgufBlockWriter().appendBytes("n", "float32", {1, 1}, &nan, 4),
                    std::exception);
  BOOST_CHECK_THROW(GgufBlockWriter().appendBytes("i", "int32", {1, 1}, &negative, 4),
                    std::exception);
  BOOST_CHECK_THROW(GgufBlockWriter().appendBytes("i", "int32", {1, 2}, &first, 4),
                    std::exception);
  BOOST_CHECK_THROW(GgufBlockWriter().appendBytes("i", "int32", {513, 1}, &first, 4),
                    std::exception);
  BOOST_REQUIRE(std::filesystem::is_empty(files.root));
  std::ofstream(path).put('x');
  std::filesystem::resize_file(path, (256ULL << 20) + 1);
  BOOST_CHECK_EXCEPTION(GgufBlockReader{path}, std::runtime_error,
    [](const auto& e) { return std::string(e.what()).find("256 MiB") != std::string::npos; });
}

BOOST_AUTO_TEST_SUITE_END()
