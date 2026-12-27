#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-oracle.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/DecodeStateIdentity.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeEpochCoordinator.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"

#include "NDNSF-DistributedInference/cpp/ndnsf-di/gguf-capture-blocks.hpp"

#include <ndn-cxx/name.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace ndnsf::di;
using namespace ndnsf::di::deepseek;
using Path = std::filesystem::path;

constexpr auto MAX_RECORD_BYTES = 32U << 20;
constexpr auto MAX_ROUNDS = 32U;
constexpr auto MAX_CONTEXT = 512U;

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
tokens(const NativeJson& value, std::size_t vocab, std::size_t maximum)
{
  require(value.is_array() && !value.empty() && value.size() <= maximum,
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

using EpochBlocks = std::map<std::size_t, std::unique_ptr<GgufBlockReader>>;

// A range of a whole-prefix reference can straddle its on-disk block boundary.
// Keep the absolute element index for diagnostics even on a one-token append.
void
compareRows(const GgufBlockReader& reference, const GgufBlockReader& candidate,
            const std::string& name, std::size_t offset, std::size_t rows,
            std::size_t stride, std::size_t integerBound, double tolerance,
            bool state = false)
{
  require(stride && stride <= (1U << 20), "invalid block stride");
  const auto batch = std::min<std::size_t>(32, (1U << 20) / stride);
  for (std::size_t first = 0; first < rows; first += batch) {
    const auto n = std::min(batch, rows - first);
    const auto a = reference.readRows(name, offset + first, n);
    const auto b = candidate.readRows(name, first, n);
    require(a.size() == n * stride * 4 && b.size() == a.size(), "block size differs: " + name);
    for (std::size_t i = 0; i < n * stride; ++i) {
      if (integerBound) {
        std::uint32_t expected;
        std::uint32_t actual;
        std::memcpy(&expected, a.data() + i * 4, 4);
        std::memcpy(&actual, b.data() + i * 4, 4);
        if (expected == actual && expected < integerBound)
          continue;
      }
      else {
        float expected;
        float actual;
        std::memcpy(&expected, a.data() + i * 4, 4);
        std::memcpy(&actual, b.data() + i * 4, 4);
        // The original layer comparator uses doubles, the state comparator floats.
        const auto gap = state ? std::abs(expected - actual)
                               : std::abs(static_cast<double>(expected) - actual);
        if (std::isfinite(gap) && gap <= tolerance)
          continue;
      }
      const auto position = (offset + first) * stride + i;
      const char* reason = integerBound ? "layer integer differs: " :
                           state ? "state outside tolerance: " : "layer value outside tolerance: ";
      throw std::invalid_argument(reason + name + " at " + std::to_string(position));
    }
  }
}

std::vector<float>
blockLogits(const GgufBlockReader& capture, std::size_t vocabulary)
{
  const auto& logits = capture.tensors().at("logits");
  require(logits.at("dtype") == "float32" && tensorShape(logits.at("shape")) ==
            std::vector<std::int64_t>{1, 1, static_cast<std::int64_t>(vocabulary)},
          "logits shape or dtype differs");
  const auto bytes = capture.readRows("logits", 0, 1);
  std::vector<float> result(vocabulary);
  require(bytes.size() == vocabulary * sizeof(float), "logits payload is incomplete");
  std::memcpy(result.data(), bytes.data(), bytes.size());
  return result;
}

void
compareLayerTensors(const NativeJson& profile, const NativeJson& reference,
                    const NativeJson& ingress, const NativeJson& terminal,
                    std::size_t count, std::size_t cut, std::int64_t rows, std::int64_t width,
                    std::int64_t referenceRows, std::int64_t offset,
                    const GgufBlockReader* ref, const GgufBlockReader* in,
                    const GgufBlockReader* out)
{
  require(rows > 0 && offset >= 0 && offset + rows <= referenceRows,
          "layer chunk outside reference");
  const auto experts = bounded(profile, "expertCount", 4096);
  const auto topK = static_cast<std::int64_t>(bounded(profile, "topK", experts));
  const auto heads = static_cast<std::int64_t>(bounded(profile, "engramHeads", 64));
  const auto headWidth = static_cast<std::int64_t>(bounded(profile, "engramHeadWidth", 1024));
  const auto rowCount = bounded(profile, "engramRowCount", 2147483647);
  const auto& engramIds = profile.at("engramLayers");
  require(engramIds.is_array() && std::all_of(engramIds.begin(), engramIds.end(),
          [](const auto& layer) { return layer.is_number_unsigned(); }),
          "invalid engram layer index");
  const auto engramLayers = engramIds.get<std::vector<std::size_t>>();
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
    auto referenceShape = shape;
    referenceShape.front() = referenceRows;
    require(expected.at("dtype") == dtype && actual.at("dtype") == dtype &&
            tensorShape(expected.at("shape")) == referenceShape &&
            tensorShape(actual.at("shape")) == shape,
            "layer tensor identity differs: " + name);
    std::size_t elements = 1;
    for (const auto dim : shape)
      elements *= dim;
    const auto stride = elements / rows;
    if (ref) {
      compareRows(*ref, *(layer < cut ? in : out), name, offset, rows, stride, integerBound, error);
      return;
    }
    const auto& values = expected.at("values");
    const auto& candidate = actual.at("values");
    require(values.is_array() && candidate.is_array() && values.size() == referenceRows * stride &&
            candidate.size() == elements, "layer tensor values are incomplete: " + name);
    for (std::size_t i = 0; i < elements; ++i) {
      const auto position = offset * stride + i;
      if (integerBound) {
        require(values[position].is_number_unsigned() && candidate[i].is_number_unsigned() &&
                values[position].get<std::uint64_t>() < integerBound &&
                values[position] == candidate[i],
                "layer integer differs: " + name + " at " + std::to_string(position));
      }
      else {
        require(values[position].is_number() && candidate[i].is_number(),
                "invalid layer value: " + name);
        const auto ref = values[position].get<double>();
        const auto obs = candidate[i].get<double>();
        if (!std::isfinite(ref) || !std::isfinite(obs) || std::abs(ref - obs) > error) {
          throw std::invalid_argument("layer value outside tolerance: " + name +
                                      " at " + std::to_string(position));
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
              const char* role, std::size_t rounds, EpochBlocks* captures)
{
  std::map<std::size_t, NativeJson> records;
  std::size_t count = 0;
  std::size_t totalBytes = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    const auto& path = entry.path();
    require(++count <= 4 * MAX_ROUNDS && path.extension() == (captures ? ".ggcap" : ".json"),
            "unexpected file in candidate capture directory");
    const auto available = (256U << 20) - totalBytes;
    require(std::filesystem::is_regular_file(entry.symlink_status()) &&
            entry.file_size() <= available, "candidate capture directory exceeds its bound");
    NativeJson doc;
    std::unique_ptr<GgufBlockReader> blocks;
    if (captures) {
      blocks = std::make_unique<GgufBlockReader>(path);
      totalBytes += blocks->size();
      doc = blocks->document();
    }
    else {
      const auto wire = readFile(path);
      totalBytes += wire.size();
      doc = nativeParseJson(wire, 16);
    }
    require(totalBytes <= (256U << 20), "candidate capture directory exceeds its bound");
    require(doc.at("schema") == (captures ? "ndnsf-di-gguf-provider-blocks-v1" :
                                            "ndnsf-di-kv-complete-v1") &&
            doc.at("provider") == participant.at("provider"), "candidate Provider mismatch");
    auto value = std::move(doc.at("record"));
    if (value.at("requestId") != request)
      continue;
    require(value.at("role") == role && value.at("attemptEpoch") == 1 &&
            value.at("gguf").at("artifactDigest") == participant.at("artifactDigest"),
            "candidate role, attempt or artifact mismatch");
    const auto epoch = bounded(value, "inferenceEpoch", rounds - 1);
    if (blocks) {
      auto& gguf = value.at("gguf");
      require(!value.contains("logits") && !gguf.contains("layerTensors"),
              "mixed inline and block observations");
      auto layers = blocks->tensors();
      if (std::string_view(role) == "Stage0") {
        const auto cut = std::to_string(bounded(gguf, "layerEnd", 40));
        require(layers.erase("h." + cut) == 1 && layers.erase("pre_mix." + cut) == 1,
                "missing cut tensor in block file");
      }
      else {
        require(layers.erase("logits") == 1, "missing block logits");
      }
      gguf["layerTensors"] = std::move(layers);
      captures->emplace(epoch, std::move(blocks));
    }
    require(records.emplace(epoch, std::move(value)).second, "duplicate committed epoch");
  }
  require(records.size() == rounds, "missing committed epoch for " + std::string(role));
  return records;
}

void
requireDirectory(const Path& path, const std::string& reason)
{
  require(std::filesystem::is_directory(std::filesystem::symlink_status(path)), reason);
}

std::size_t
argmaxToken(const std::vector<float>& values)
{
  require(!values.empty() &&
          std::all_of(values.begin(), values.end(),
                      [](float value) { return std::isfinite(value); }),
          "logit is not finite");
  // max_element retains the first token in a tie, as in the reference runner.
  return std::max_element(values.begin(), values.end()) - values.begin();
}

// Check for extra entries as well as missing data. Each required path is
// resolved by its canonical name and checked for its type before reading.
void
requireEntryCount(const Path& directory, std::size_t expected)
{
  requireDirectory(directory, "expected a regular reference directory: " + directory.string());
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    require(++count <= expected, "unexpected reference entry: " + entry.path().string());
  }
  require(count == expected, "incomplete reference directory: " + directory.string());
}

struct FullPrefixReference
{
  std::vector<std::int64_t> generatedTokens;
  std::vector<Path> directories;
};

FullPrefixReference
readFullPrefixReference(const Path& reference, const std::vector<std::int64_t>& initialPrompt,
                        std::size_t vocabulary, std::size_t context, std::size_t cut,
                        std::size_t eos, std::size_t maximum, bool blocks)
{
  requireDirectory(reference, "full-prefix reference directory is missing");
  auto prompt = initialPrompt;
  FullPrefixReference result;
  for (std::size_t index = 0; index < maximum; ++index) {
    const auto directory = reference / ("prefix-" + std::to_string(index));
    requireEntryCount(directory, blocks ? 2 : 3);
    if (!blocks)
      requireEntryCount(directory / "layers", 1);
    const auto complete = nativeParseJson(readFile(directory / "complete.json", 65536), 8);
    require(tokens(complete.at("promptTokens"), vocabulary, context) == prompt &&
            complete.at("cut") == cut && complete.at("context") == context &&
            complete.at("eosToken") == eos &&
            bounded(complete, "maxNewTokens", 1) == 1,
            "full-prefix reference completion does not match the frozen workload");
    const auto generated = tokens(complete.at("generatedTokens"), vocabulary, 1);
    result.generatedTokens.push_back(generated.front());
    result.directories.push_back(directory);
    if (static_cast<std::size_t>(generated.front()) == eos)
      break;
    prompt.push_back(generated.front());
  }
  requireEntryCount(reference, result.directories.size());
  return result;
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

  const auto context = bounded(policy, "context", MAX_CONTEXT);
  const auto prompt = tokens(policy.at("promptTokens"), vocabulary, context);
  require(prompt.size() + maximum - 1 <= context,
          "oracle workload exceeds context");

  const bool blocks = policy.contains("captureFormat");
  std::string positionPolicy;
  if (blocks) {
    require(layers != 40 || vocabulary == 129280,
            "40-layer block capture requires the full vocabulary");
    positionPolicy = policy.at("positionPolicyDigest").get<std::string>();
    require(decode_state_identity_detail::isSha256Digest(positionPolicy),
            "invalid position policy digest");
    require(policy.at("captureFormat") == "blocks-v1" && policy.contains("layerOracle"),
            "unsupported capture format or missing layer profile");
  }
  bool fullPrefix = false;
  const auto mode = policy.find("referenceMode");
  if (mode != policy.end()) {
    require(mode->is_string(), "invalid referenceMode");
    require(mode->get<std::string>() == "full-prefix", "unsupported referenceMode");
    fullPrefix = true;
  }
  const auto layerProfile = policy.find("layerOracle");
  require(layers != 40 || layerProfile != policy.end(), "1017 comparison requires a layer oracle");
  if (fullPrefix)
    require(layerProfile != policy.end(), "full-prefix comparison requires a layer oracle");

  std::vector<std::int64_t> generated;
  FullPrefixReference fullReference;
  bool endedByEos = false;
  if (fullPrefix) {
    fullReference = readFullPrefixReference(reference, prompt, vocabulary, context, cut, eos,
                                            maximum, blocks);
    generated = fullReference.generatedTokens;
    endedByEos = !generated.empty() && static_cast<std::size_t>(generated.back()) == eos;
  }
  else {
    const auto complete = nativeParseJson(readFile(reference / "complete.json", 65536), 8);
    require(tokens(complete.at("promptTokens"), vocabulary, context) == prompt &&
            complete.at("cut") == cut && complete.at("context") == context &&
            complete.at("eosToken") == eos && complete.at("maxNewTokens") == maximum,
            "reference completion does not match the frozen workload");
    generated = tokens(complete.at("generatedTokens"), vocabulary, MAX_ROUNDS);
    endedByEos = static_cast<std::size_t>(generated.back()) == eos;
  }
  require(generated.size() >= minimum, "reference did not cover the required decode epochs");
  require(generated.size() <= maximum && (endedByEos || generated.size() == maximum) &&
          std::none_of(generated.begin(), std::prev(generated.end()),
            [&](auto token) { return static_cast<std::size_t>(token) == eos; }),
          "reference stopped outside the frozen EOS or token limit");
  require(requester.at("schema") == "NDNSF-DI-FINAL-V1", "invalid Requester final schema");
  const auto delivered = tokens(requester.at("tokenIds"), vocabulary, MAX_ROUNDS);
  const bool correctFinish = requester.at("finishReason") == (endedByEos ? "eos" : "max_tokens");
  if (!fullPrefix) {
    require(correctFinish && delivered == generated,
            "Requester final result differs from the reference");
    std::size_t referenceFiles = 0;
    for (const auto& entry : std::filesystem::directory_iterator(reference)) {
      if (!blocks && entry.path().filename() == "layers" &&
          std::filesystem::is_directory(entry.symlink_status())) {
        continue;
      }
      const auto ext = blocks && entry.path().filename() != "complete.json" ? ".ggcap" : ".json";
      require(++referenceFiles <= generated.size() + 1 && entry.path().extension() == ext,
              "unexpected file in reference capture directory");
    }
    require(referenceFiles == generated.size() + 1, "reference epoch files are incomplete");
    if (!blocks && layerProfile != policy.end()) {
      std::size_t records = 0;
      for (const auto& entry : std::filesystem::directory_iterator(reference / "layers")) {
        require(++records <= generated.size() && entry.path().extension() == ".json",
                "unexpected layer oracle file");
      }
      require(records == generated.size(), "missing layer oracle epoch");
    }
  }
  EpochBlocks leftFiles;
  EpochBlocks rightFiles;
  const auto left = readCandidate(ingress, participants[0], request, "Stage0", delivered.size(),
                                  blocks ? &leftFiles : nullptr);
  const auto right = readCandidate(terminal, participants[1], request, "Stage1", delivered.size(),
                                   blocks ? &rightFiles : nullptr);

  DeepSeekV41OraclePolicy tolerances;
  tolerances.logitsAbsoluteTolerance = policy.at("logitsAbsoluteTolerance").get<float>();
  tolerances.stateAbsoluteTolerance = policy.at("stateAbsoluteTolerance").get<float>();
  tolerances.maxRounds = 1;
  const auto cutName = std::to_string(cut);
  tolerances.requiredStateSlices = {"h." + cutName, "pre_mix." + cutName};
  auto prefix = prompt;
  for (std::size_t epoch = 0; epoch < generated.size(); ++epoch) {
    if (epoch == delivered.size())
      return {false, epoch, "Requester stopped before the reference"};
    // Legacy callers read lineage errors from stderr. Full-prefix comparisons
    // also identify the first affected prediction for those errors.
    bool checkingLineage = true;
    try {
      const auto& source = left.at(epoch);
      const auto& sink = right.at(epoch);
      for (const auto* field : {"planDigest", "generationId", "streamEpoch", "positionDigest",
                                "logicalPrefixDigest", "logicalPrefixTokenCount",
                                "transitionKind"}) {
        require(source.at(field) == sink.at(field),
                std::string("cross-role lineage differs: ") + field);
      }
      for (const auto* field : {"planDigest", "generationId", "streamEpoch", "providerBootId"}) {
        require(source.at(field) == left.at(0).at(field) && sink.at(field) == right.at(0).at(field),
                std::string("execution incarnation changed: ") + field);
      }
      require(!source.at("generationId").get<std::string>().empty() &&
              !source.at("providerBootId").get<std::string>().empty() &&
              !sink.at("providerBootId").get<std::string>().empty() &&
              source.at("streamEpoch") == 1 &&
              decode_state_identity_detail::isSha256Digest(
                source.at("planDigest").get<std::string>()) &&
              decode_state_identity_detail::isSha256Digest(
                source.at("positionDigest").get<std::string>()) &&
              source.at("transitionKind") == (epoch == 0 ? "PREFILL" : "DECODE") &&
              source.at("logicalPrefixTokenCount") == prefix.size() &&
              source.at("logicalPrefixDigest") == nativeGenerationStatePrefixDigest(
                prefix, prompt.size(), tokenizer),
              "execution lineage differs from the frozen prefix");

      if (blocks) {
        const auto logical = source.at("logicalPrefixDigest").get<std::string>();
        require(source.at("positionDigest") ==
                  nativeGenerationStatePositionDigest(positionPolicy, logical, prefix.size()),
                "position digest differs from the frozen policy");
      }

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

      // Each independent invocation calls its only epoch 0. The live operation
      // keeps its original epoch and lineage, verified above.
      const auto refEpoch = fullPrefix ? 0 : epoch;
      const auto& directory = fullPrefix ? fullReference.directories.at(epoch) : reference;
      const auto filename = "epoch-" + std::to_string(refEpoch) + (blocks ? ".ggcap" : ".json");
      const auto first = fullPrefix ? 0 : epoch;
      const auto rows = static_cast<std::int64_t>(first == 0 ? prefix.size() : 1);
      checkingLineage = false;
      std::unique_ptr<GgufBlockReader> ref;
      DeepSeekV41OracleTypedCapture expected;
      if (blocks) {
        ref = std::make_unique<GgufBlockReader>(directory / filename);
        const auto& doc = ref->document();
        require(doc.size() == 6 && doc.at("schema") == "ndnsf-di-gguf-reference-blocks-v1" &&
                doc.at("modelDigest") == model && doc.at("sourceRevision") == revision &&
                bounded(doc, "epoch", MAX_ROUNDS) == refEpoch,
                "reference block identity differs");
        DeepSeekV41OracleRound step;
        step.tokens = tokens(NativeJson::array({doc.at("token")}), vocabulary, 1);
        step.logits = blockLogits(*ref, vocabulary);
        expected.rounds.push_back(std::move(step));
        const auto& ids = doc.at("stateIdentities");
        require(ids.is_object() && ids.size() == 2, "cut tensor set differs");
        for (const auto& name : tolerances.requiredStateSlices) {
          const auto& id = ids.at(name);
          const auto& tensor = ref->tensors().at(name);
          require(id.size() == 5 && id.at("role") == "Stage0" &&
                  bounded(id, "rank", 0) == 0 &&
                  bounded(id, "epoch", MAX_ROUNDS) == refEpoch && id.at("dtype") == "float32" &&
                  id.at("dtype") == tensor.at("dtype") &&
                  tensorShape(id.at("shape")) == tensorShape(tensor.at("shape")),
                  "reference state identity differs: " + name);
          expected.stateIdentities.emplace(name,
            DeepSeekV41OracleStateIdentity{"Stage0", 0, refEpoch, "float32",
                                            tensorShape(id.at("shape"))});
        }
      }
      else {
        expected = nativeBindOracleCaptureToManifest(readFile(directory / filename), model, revision);
      }
      require(expected.rounds.size() == 1 &&
              expected.rounds[0].tokens == std::vector<std::int64_t>{generated[epoch]} &&
              expected.rounds[0].logits.size() == vocabulary,
              "reference epoch output is incomplete");
      tolerances.referenceStateIdentities = std::move(expected.stateIdentities);
      tolerances.requiredStateShapes = {
        {"h." + cutName, {rows, 4, static_cast<std::int64_t>(width)}},
        {"pre_mix." + cutName, {rows, 4}}};
      tolerances.candidateStateIdentities.clear();
      require(tolerances.referenceStateIdentities.size() == 2, "cut tensor set differs");

      NativeJson layerRecord;
      if (blocks) {
        auto layersOnly = ref->tensors();
        layersOnly.erase("logits");
        for (const auto& [name, shape] : tolerances.requiredStateShapes) {
          require(tensorShape(layersOnly.at(name).at("shape")) == shape,
                  "reference block state shape differs: " + name);
          layersOnly.erase(name);
        }
        layerRecord["tensors"] = std::move(layersOnly);
      }
      else if (layerProfile != policy.end()) {
        layerRecord = nativeParseJson(readFile(directory / "layers" / filename), 10);
        require(layerRecord.at("schema") == "ndnsf-di-gguf-layer-oracle-v1" &&
                layerRecord.at("modelDigest") == model &&
                layerRecord.at("sourceRevision") == revision &&
                layerRecord.at("epoch") == refEpoch, "layer oracle epoch identity differs");
      }

      DeepSeekV41OracleRound actual;
      actual.tokens = tokens(NativeJson::array({dst.at("sampledToken")}), vocabulary, 1);
      if (blocks) {
        actual.logits = blockLogits(*rightFiles.at(epoch), vocabulary);
      }
      else {
        const auto& logits = sink.at("logits");
        require(logits.is_array() && logits.size() == 1 && logits[0].at("inputName") == "logits" &&
                logits[0].at("elementType") == "float32" &&
                tensorShape(logits[0].at("shape")) ==
                  std::vector<std::int64_t>{1, 1, static_cast<std::int64_t>(vocabulary)},
                "terminal logits shape or dtype differs");
        actual.logits = floatValues(logits[0].at("values"));
      }
      if (fullPrefix || blocks) {
        require(argmaxToken(expected.rounds[0].logits) ==
                  static_cast<std::size_t>(generated[epoch]),
                "reference greedy token differs from its argmax");
        require(argmaxToken(actual.logits) == static_cast<std::size_t>(actual.tokens.front()),
                "candidate greedy token differs from its argmax");
      }

      // Compare each committed chunk directly against its rows in this
      // reference. Keep only the two cut arrays for the shared state checker.
      std::int64_t offset = 0;
      for (auto e = first; e <= epoch; ++e) {
        const auto n = static_cast<std::int64_t>(e == 0 ? prompt.size() : 1);
        const auto& chunk = left.at(e);
        if (layerProfile != policy.end()) {
          compareLayerTensors(*layerProfile, layerRecord.at("tensors"),
                              chunk.at("gguf").at("layerTensors"),
                              right.at(e).at("gguf").at("layerTensors"),
                              layers, cut, n, width, rows, offset, ref.get(),
                              blocks ? leftFiles.at(e).get() : nullptr,
                              blocks ? rightFiles.at(e).get() : nullptr);
        }
        if (blocks) {
          const auto& observation = *leftFiles.at(e);
          for (const auto& [name, shape] : tolerances.requiredStateShapes) {
            const auto& state = observation.tensors().at(name);
            auto partShape = shape;
            partShape.front() = n;
            require(state.at("dtype") == "float32" &&
                    tensorShape(state.at("shape")) == partShape,
                    "cut tensor identity differs: " + name);
            const auto stride = 4 * (shape.size() == 3 ? width : 1);
            compareRows(*ref, observation, name, offset, n, stride, 0,
                        tolerances.stateAbsoluteTolerance, true);
          }
          offset += n;
          continue;
        }
        const auto& states = chunk.at("logits");
        require(states.is_array() && states.size() == 2, "cut tensor set differs");
        std::set<std::string> seen;
        for (const auto& state : states) {
          const auto tensor = state.at("inputName").get<std::string>();
          require(seen.insert(tensor).second, "duplicate cut tensor");
          auto shape = tolerances.requiredStateShapes.at(tensor);
          shape.front() = n;
          require(tensorShape(state.at("shape")) == shape &&
                  state.at("elementType") == "float32", "cut tensor identity differs");
          auto values = floatValues(state.at("values"));
          const auto elements = n * 4 * (shape.size() == 3 ? width : 1);
          require(values.size() == elements, "cut tensor values are incomplete");
          auto& joined = actual.states[tensor];
          joined.insert(joined.end(), values.begin(), values.end());
        }
        offset += n;
      }
      require(offset == rows, "incomplete prefix coverage");
      for (const auto& [tensor, shape] : tolerances.requiredStateShapes) {
        tolerances.candidateStateIdentities.emplace(tensor,
          DeepSeekV41OracleStateIdentity{"Stage0", 0, refEpoch, "float32", shape});
      }
      // Block payloads and their full shapes were checked above. Keep both
      // original identities for the shared identity, token and score comparison.
      auto checks = tolerances;
      if (blocks) {
        checks.requiredStateSlices.clear();
        checks.requiredStateShapes.clear();
      }
      auto compared = nativeCompareDeepSeekOracle(expected.rounds, {std::move(actual)}, checks);
      if (!compared.matched) {
        compared.firstMismatchRound = epoch;
        return compared;
      }
    }
    catch (const std::exception& error) {
      if (!fullPrefix && !blocks && checkingLineage)
        throw;
      return {false, epoch, error.what()};
    }
    if (delivered[epoch] != generated[epoch])
      return {false, epoch, "Requester token differs from the reference"};
    prefix.push_back(generated[epoch]);
  }
  if (delivered.size() != generated.size() || !correctFinish)
    return {false, generated.size(), "Requester stopping condition differs from the reference"};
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
