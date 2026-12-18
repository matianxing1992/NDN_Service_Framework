#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DecodeStateIdentity.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::deepseek;
using Path = std::filesystem::path;

constexpr auto MAX_RECORD_BYTES = 32U << 20;
constexpr auto MAX_ROUNDS = 32U;

void
require(bool condition, const std::string& reason)
{
  if (!condition)
    throw std::invalid_argument(reason);
}

std::string
readFile(const Path& file, std::size_t limit = MAX_RECORD_BYTES)
{
  require(std::filesystem::is_regular_file(std::filesystem::symlink_status(file)),
          "expected regular evidence file: " + file.string());
  std::ifstream input(file, std::ios::binary | std::ios::ate);
  const auto size = input.tellg();
  require(size > 0 && size <= static_cast<std::streamoff>(limit),
          "evidence file exceeds its bound: " + file.string());
  std::string data(static_cast<std::size_t>(size), '\0');
  input.seekg(0);
  require(static_cast<bool>(input.read(data.data(), size)) &&
          input.peek() == std::char_traits<char>::eof(), "evidence read failed: " + file.string());
  return data;
}

std::size_t
bounded(const NativeJson& root, const char* name, std::size_t maximum)
{
  const auto& value = root.at(name);
  require(value.is_number_unsigned() && value.get<std::uint64_t>() <= maximum,
          std::string("invalid frozen value: ") + name);
  return value.get<std::size_t>();
}

std::vector<std::int64_t>
tokens(const NativeJson& value, std::size_t vocab)
{
  require(value.is_array() && !value.empty() && value.size() <= MAX_ROUNDS,
          "token list exceeds its bound");
  for (const auto& token : value) {
    require(token.is_number_unsigned() && token.get<std::uint64_t>() < vocab,
            "token outside the frozen vocabulary");
  }
  return value.get<std::vector<std::int64_t>>();
}

std::vector<float>
floatValues(const NativeJson& value)
{
  require(value.is_array() && value.size() <= (1U << 20) &&
          std::all_of(value.begin(), value.end(), [](const auto& item) { return item.is_number(); }),
          "invalid candidate tensor values");
  return value.get<std::vector<float>>();
}

std::vector<std::int64_t>
tensorShape(const NativeJson& value)
{
  require(value.is_array() && value.size() <= 3 &&
          std::all_of(value.begin(), value.end(), [](const auto& dim) {
            return dim.is_number_unsigned() && dim.template get<std::uint64_t>() <= (1U << 20);
          }), "invalid candidate tensor shape");
  return value.get<std::vector<std::int64_t>>();
}

void
compareLayerTensors(const NativeJson& profile, const NativeJson& reference,
                    const NativeJson& ingress, const NativeJson& terminal,
                    std::size_t count, std::size_t cut, std::int64_t rows, std::int64_t width)
{
  const auto experts = bounded(profile, "expertCount", 4096);
  const auto topK = static_cast<std::int64_t>(bounded(profile, "topK", experts));
  const auto heads = static_cast<std::int64_t>(bounded(profile, "engramHeads", 64));
  const auto headWidth = static_cast<std::int64_t>(bounded(profile, "engramHeadWidth", 1024));
  const auto rowCount = bounded(profile, "engramRowCount", 2147483647);
  const auto engramLayers = profile.at("engramLayers").get<std::vector<std::size_t>>();
  require(topK > 0 && heads > 0 && headWidth > 0 && rowCount > 0 &&
          !engramLayers.empty() && engramLayers.size() <= count &&
          std::is_sorted(engramLayers.begin(), engramLayers.end()) &&
          std::adjacent_find(engramLayers.begin(), engramLayers.end()) == engramLayers.end() &&
          engramLayers.back() < count, "invalid frozen layer profile");
  if (count == 40) {
    require(width == 5120 && experts == 384 && topK == 6 && heads == 24 && headWidth == 256 &&
            rowCount == 768'022'850 && engramLayers == std::vector<std::size_t>{1, 14},
            "1017 layer profile differs from the frozen geometry");
  }
  const auto tolerance = [&](const char* name) {
    const auto result = profile.at(name).get<double>();
    require(std::isfinite(result) && result >= 0, std::string("invalid tolerance: ") + name);
    return result;
  };
  const auto routeError = tolerance("routeWeightAbsoluteTolerance");
  const auto sharedError = tolerance("sharedExpertAbsoluteTolerance");
  const auto tableError = tolerance("engramRowsAbsoluteTolerance");
  const auto engramError = tolerance("engramOutputAbsoluteTolerance");
  require(reference.is_object() && ingress.is_object() && terminal.is_object(),
          "missing epoch layer tensor set");
  const auto diagnostic = [](const std::string& name) {
    return name.rfind("ffn_norm-", 0) == 0 || name.rfind("hc_attn_pre-", 0) == 0 ||
           name.rfind("hc_ffn_pre-", 0) == 0;
  };
  const auto countTensors = [&](const NativeJson& set) {
    std::size_t count = 0;
    for (const auto& item : set.items())
      if (!diagnostic(item.key()))
        ++count;
    return count;
  };
  std::size_t left = 0;
  std::size_t right = 0;
  const auto compareTensor = [&](std::size_t layer, std::string name,
                                 const std::vector<std::int64_t>& shape, double error,
                                 std::size_t integerBound = 0) {
    const auto& stage = layer < cut ? ingress : terminal;
    ++(layer < cut ? left : right);
    require(reference.contains(name) && stage.contains(name), "missing layer tensor: " + name);
    const auto& expected = reference.at(name);
    const auto& actual = stage.at(name);
    const auto* dtype = integerBound ? "int32" : "float32";
    require(expected.at("dtype") == dtype && actual.at("dtype") == dtype &&
            tensorShape(expected.at("shape")) == shape && tensorShape(actual.at("shape")) == shape,
            "layer tensor identity differs: " + name);
    std::size_t elements = 1;
    for (const auto dim : shape)
      elements *= dim;
    const auto& values = expected.at("values");
    const auto& candidate = actual.at("values");
    require(values.is_array() && candidate.is_array() && values.size() == elements &&
            candidate.size() == elements, "layer tensor values are incomplete: " + name);
    for (std::size_t i = 0; i < elements; ++i) {
      if (integerBound) {
        require(values[i].is_number_unsigned() && candidate[i].is_number_unsigned() &&
                values[i].get<std::uint64_t>() < integerBound && values[i] == candidate[i],
                "layer integer differs: " + name + " at " + std::to_string(i));
      }
      else {
        require(values[i].is_number() && candidate[i].is_number(), "invalid layer value: " + name);
        const auto ref = values[i].get<double>();
        const auto obs = candidate[i].get<double>();
        if (!std::isfinite(ref) || !std::isfinite(obs) || std::abs(ref - obs) > error) {
          throw std::invalid_argument("layer value outside tolerance: " + name +
                                      " at " + std::to_string(i));
        }
      }
    }
  };
  for (std::size_t layer = 0; layer < count; ++layer) {
    const auto suffix = "-" + std::to_string(layer);
    compareTensor(layer, "ffn_moe_topk" + suffix, {rows, topK}, 0, experts);
    compareTensor(layer, "ffn_moe_weights_scaled" + suffix, {rows, topK}, routeError);
    compareTensor(layer, "ffn_shexp" + suffix, {rows, width}, sharedError);
    if (std::binary_search(engramLayers.begin(), engramLayers.end(), layer)) {
      compareTensor(layer, "engram_ids" + suffix, {rows, heads}, 0, rowCount);
      compareTensor(layer, "engram_rows" + suffix, {rows, heads, headWidth}, tableError);
      compareTensor(layer, "engram_out" + suffix, {rows, 4, width}, engramError);
    }
  }
  require(countTensors(reference) == left + right && countTensors(ingress) == left &&
          countTensors(terminal) == right, "unexpected layer tensor in capture");
}

std::map<std::size_t, NativeJson>
readCandidate(const Path& directory, const NativeJson& participant, const std::string& request,
              const char* role, std::size_t rounds)
{
  std::map<std::size_t, NativeJson> records;
  std::size_t count = 0;
  std::size_t totalBytes = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    require(++count <= 4 * MAX_ROUNDS && entry.path().extension() == ".json",
            "unexpected file in candidate capture directory");
    const auto wire = readFile(entry.path());
    totalBytes += wire.size();
    require(totalBytes <= (256U << 20), "candidate capture directory exceeds its bound");
    auto doc = nativeParseJson(wire, 16);
    require(doc.at("schema") == "ndnsf-di-kv-complete-v1" &&
            doc.at("provider") == participant.at("provider"), "candidate Provider mismatch");
    auto value = std::move(doc.at("record"));
    if (value.at("requestId") != request)
      continue;
    require(value.at("role") == role && value.at("attemptEpoch") == 1 &&
            value.at("gguf").at("artifactDigest") == participant.at("artifactDigest"),
            "candidate role, attempt or artifact mismatch");
    const auto epoch = bounded(value, "inferenceEpoch", rounds - 1);
    require(records.emplace(epoch, std::move(value)).second, "duplicate committed epoch");
  }
  require(records.size() == rounds, "missing committed epoch for " + std::string(role));
  return records;
}

DeepSeekV41OracleComparison
compare(const NativeJson& policy, const Path& reference, const Path& ingress, const Path& terminal,
        const NativeJson& requester, const std::string& request)
{
  require(policy.at("schema") == "ndnsf-di-gguf-pp-oracle-v1" && request.size() <= 4096 &&
          !ndn::Name(request).empty(), "invalid oracle policy or request identity");
  const auto vocabulary = bounded(policy, "vocabularySize", 1U << 20);
  const auto width = bounded(policy, "hiddenSize", 8192);
  const auto layers = bounded(policy, "layerCount", 40);
  const auto cut = bounded(policy, "cut", layers);
  const auto eos = bounded(policy, "eosToken", vocabulary);
  const auto maximum = bounded(policy, "maxNewTokens", MAX_ROUNDS);
  const auto minimum = policy.contains("minNewTokens")
    ? bounded(policy, "minNewTokens", maximum) : 1;
  require(width && cut && cut < layers && eos < vocabulary && minimum && maximum,
          "invalid frozen model dimensions or generation limits");
  const auto model = policy.at("modelDigest").get<std::string>();
  const auto revision = policy.at("sourceRevision").get<std::string>();
  const auto tokenizer = policy.at("tokenizerDigest").get<std::string>();
  const auto& participants = policy.at("participants");
  require(participants.is_array() && participants.size() == 2 &&
          participants[0].at("provider") != participants[1].at("provider"),
          "expected two distinct Providers");
  const auto producer = ndn::Name(participants[0].at("provider").get<std::string>());
  const auto consumer = ndn::Name(participants[1].at("provider").get<std::string>());
  require(!producer.empty() && !consumer.empty() && producer != consumer,
          "invalid Provider identity");
  for (const auto& participant : participants) {
    require(decode_state_identity_detail::isSha256Digest(
              participant.at("artifactDigest").get<std::string>()), "invalid artifact digest");
  }
  require(decode_state_identity_detail::isSha256Digest(model) &&
          revision.size() == 40 && revision.find_first_not_of("0123456789abcdef") == revision.npos,
          "invalid model manifest identity");

  const auto prompt = tokens(policy.at("promptTokens"), vocabulary);
  const auto context = bounded(policy, "context", 512);
  require(prompt.size() + maximum - 1 <= context, "oracle workload exceeds context");
  const auto complete = nativeParseJson(readFile(reference / "complete.json", 65536), 8);
  require(tokens(complete.at("promptTokens"), vocabulary) == prompt &&
          complete.at("cut") == cut && complete.at("context") == context &&
          complete.at("eosToken") == eos && complete.at("maxNewTokens") == maximum,
          "reference completion does not match the frozen workload");
  const auto generated = tokens(complete.at("generatedTokens"), vocabulary);
  require(generated.size() >= minimum, "reference did not cover the required decode epochs");
  const bool endedByEos = static_cast<std::size_t>(generated.back()) == eos;
  require(generated.size() <= maximum && (endedByEos || generated.size() == maximum) &&
          std::none_of(generated.begin(), std::prev(generated.end()),
            [&](auto token) { return static_cast<std::size_t>(token) == eos; }),
          "reference stopped outside the frozen EOS or token limit");
  require(requester.at("schema") == "NDNSF-DI-FINAL-V1" &&
          requester.at("finishReason") == (endedByEos ? "eos" : "max_tokens") &&
          tokens(requester.at("tokenIds"), vocabulary) == generated,
          "Requester final result differs from the reference");

  std::size_t referenceFiles = 0;
  for (const auto& entry : std::filesystem::directory_iterator(reference)) {
    if (entry.path().filename() == "layers" &&
        std::filesystem::is_directory(entry.symlink_status())) {
      continue;
    }
    require(++referenceFiles <= generated.size() + 1 && entry.path().extension() == ".json",
            "unexpected file in reference capture directory");
  }
  require(referenceFiles == generated.size() + 1, "reference epoch files are incomplete");
  const auto layerProfile = policy.find("layerOracle");
  require(layers != 40 || layerProfile != policy.end(), "1017 comparison requires a layer oracle");
  if (layerProfile != policy.end()) {
    std::size_t records = 0;
    for (const auto& entry : std::filesystem::directory_iterator(reference / "layers")) {
      require(++records <= generated.size() && entry.path().extension() == ".json",
              "unexpected layer oracle file");
    }
    require(records == generated.size(), "missing layer oracle epoch");
  }
  const auto left = readCandidate(ingress, participants[0], request, "Stage0", generated.size());
  const auto right = readCandidate(terminal, participants[1], request, "Stage1", generated.size());

  DeepSeekV41OraclePolicy tolerances;
  tolerances.logitsAbsoluteTolerance = policy.at("logitsAbsoluteTolerance").get<float>();
  tolerances.stateAbsoluteTolerance = policy.at("stateAbsoluteTolerance").get<float>();
  tolerances.maxRounds = 1;
  const auto cutName = std::to_string(cut);
  tolerances.requiredStateSlices = {"h." + cutName, "pre_mix." + cutName};
  auto prefix = prompt;
  for (std::size_t epoch = 0; epoch < generated.size(); ++epoch) {
    const auto& source = left.at(epoch);
    const auto& sink = right.at(epoch);
    for (const auto* field : {"planDigest", "generationId", "streamEpoch", "positionDigest",
                             "logicalPrefixDigest", "logicalPrefixTokenCount", "transitionKind"}) {
      require(source.at(field) == sink.at(field), std::string("cross-role lineage differs: ") + field);
    }
    for (const auto* field : {"planDigest", "generationId", "streamEpoch", "providerBootId"}) {
      require(source.at(field) == left.at(0).at(field) && sink.at(field) == right.at(0).at(field),
              std::string("execution incarnation changed: ") + field);
    }
    require(!source.at("generationId").get<std::string>().empty() &&
            !source.at("providerBootId").get<std::string>().empty() &&
            !sink.at("providerBootId").get<std::string>().empty() &&
            source.at("streamEpoch") == 1 &&
            decode_state_identity_detail::isSha256Digest(source.at("planDigest").get<std::string>()) &&
            decode_state_identity_detail::isSha256Digest(source.at("positionDigest").get<std::string>()) &&
            source.at("transitionKind") == (epoch == 0 ? "PREFILL" : "DECODE") &&
            source.at("logicalPrefixTokenCount") == prefix.size() &&
            source.at("logicalPrefixDigest") == nativeGenerationStatePrefixDigest(
              prefix, prompt.size(), tokenizer), "execution lineage differs from the frozen prefix");

    const auto& src = source.at("gguf");
    const auto& dst = sink.at("gguf");
    require(src.at("modelDigest") == model && dst.at("modelDigest") == model &&
            src.at("tokenizerDigest") == tokenizer && dst.at("tokenizerDigest") == tokenizer &&
            src.at("layerBegin") == 0 && src.at("layerEnd") == cut &&
            dst.at("layerBegin") == cut && dst.at("layerEnd") == layers,
            "candidate model or stage boundary differs from the frozen manifest");
    const auto name = ndn::Name(src.at("publishedDataName").get<std::string>());
    require(producer.isPrefixOf(name) && name.size() > producer.size() &&
            dst.at("receivedDataName") == src.at("publishedDataName"),
            "committed cut has different published and admitted Data names");

    auto expected = nativeBindOracleCaptureToManifest(readFile(reference /
      ("epoch-" + std::to_string(epoch) + ".json")), model, revision);
    require(expected.rounds.size() == 1 &&
            expected.rounds[0].tokens == std::vector<std::int64_t>{generated[epoch]} &&
            expected.rounds[0].logits.size() == vocabulary, "reference epoch output is incomplete");
    tolerances.referenceStateIdentities = std::move(expected.stateIdentities);
    tolerances.candidateStateIdentities.clear();
    const auto rows = static_cast<std::int64_t>(epoch == 0 ? prompt.size() : 1);
    if (layerProfile != policy.end()) {
      try {
        const auto layerRecord = nativeParseJson(readFile(reference / "layers" /
          ("epoch-" + std::to_string(epoch) + ".json")), 10);
        require(layerRecord.at("schema") == "ndnsf-di-gguf-layer-oracle-v1" &&
                layerRecord.at("modelDigest") == model && layerRecord.at("sourceRevision") == revision &&
                layerRecord.at("epoch") == epoch, "layer oracle epoch identity differs");
        compareLayerTensors(*layerProfile, layerRecord.at("tensors"), src.at("layerTensors"),
                            dst.at("layerTensors"), layers, cut, rows, width);
      }
      catch (const std::exception& error) {
        return {false, epoch, error.what()};
      }
    }
    tolerances.requiredStateShapes = {{"h." + cutName, {rows, 4, static_cast<std::int64_t>(width)}},
                                      {"pre_mix." + cutName, {rows, 4}}};
    DeepSeekV41OracleRound actual;
    actual.tokens = tokens(NativeJson::array({dst.at("sampledToken")}), vocabulary);
    const auto& logits = sink.at("logits");
    require(logits.is_array() && logits.size() == 1 && logits[0].at("inputName") == "logits" &&
            logits[0].at("elementType") == "float32" &&
            tensorShape(logits[0].at("shape")) ==
              std::vector<std::int64_t>{1, 1, static_cast<std::int64_t>(vocabulary)},
            "terminal logits shape or dtype differs");
    actual.logits = floatValues(logits[0].at("values"));
    const auto& states = source.at("logits");
    require(states.is_array() && states.size() == tolerances.requiredStateSlices.size() &&
            tolerances.referenceStateIdentities.size() == states.size(), "cut tensor set differs");
    for (const auto& state : states) {
      const auto tensorName = state.at("inputName").get<std::string>();
      const auto shape = tensorShape(state.at("shape"));
      const auto& referenceIdentity = tolerances.referenceStateIdentities.at(tensorName);
      require(shape == tolerances.requiredStateShapes.at(tensorName) &&
              referenceIdentity.role == "Stage0" && referenceIdentity.rank == 0 &&
              referenceIdentity.epoch == epoch && referenceIdentity.dtype == "float32" &&
              state.at("elementType") == "float32", "cut tensor identity differs");
      require(actual.states.emplace(tensorName, floatValues(state.at("values"))).second,
              "duplicate cut tensor");
      tolerances.candidateStateIdentities.emplace(tensorName,
        DeepSeekV41OracleStateIdentity{"Stage0", 0, epoch, "float32", shape});
    }
    auto compared = nativeCompareDeepSeekOracle(expected.rounds, {std::move(actual)}, tolerances);
    if (!compared.matched) {
      compared.firstMismatchRound = epoch;
      return compared;
    }
    prefix.push_back(generated[epoch]);
  }
  return {true, generated.size(), {}};
}

} // namespace

int
main(int argc, char* argv[])
{
  if (argc != 7) {
    std::cerr << "usage: ndnsf-di-gguf-compare POLICY REFERENCE_DIR INGRESS_DIR TERMINAL_DIR "
                 "REQUESTER_FINAL REQUEST_ID\n";
    return 2;
  }
  try {
    const auto policy = readFile(argv[1], 65536);
    const auto result = compare(nativeParseJson(policy, 16), argv[2], argv[3], argv[4],
                                nativeParseJson(readFile(argv[5], 65536), 8), argv[6]);
    std::cout << nativeCanonicalJson({{"matched", result.matched},
      {"matchedEpochs", result.firstMismatchRound}, {"reason", result.reason},
      {"requestId", argv[6]}, {"policyDigest", nativePlanningDigest(policy)}}) << '\n';
    return result.matched ? 0 : 1;
  }
  catch (const std::exception& error) {
    std::cerr << "GGUF PP oracle: " << error.what() << '\n';
    return 1;
  }
}
