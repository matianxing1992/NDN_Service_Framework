// Spec272 T02 batch 3 (C4/C5): executable DeepSeek-V4.1 plans and the runner
// state contract.
//
// The cases cover:
//   * the real generated toy artifacts and the exported T03 catalogs loaded
//     through the production NativeRequestCatalog DEEPSEEK_V41 route.  The two
//     exported layouts are cut from one canonical source graph and one sealed
//     model manifest (C3): the FULL single role takes the whole graph, the
//     pipeline takes the two layer intervals, and the canonical source carries
//     one shared Engram tail state expressed as an explicit cross-role epoch
//     tensor;
//   * a FULL single-role V2 plan executed on generated/deepseek_v41_toy_full.onnx
//     through the real whole-region runner and ORT, compared step by step with
//     the frozen C++ reference;
//   * a two-role V2 plan executed on the generated role0/role1 artifacts with
//     the h/pre_mix epoch handoff, compared with the same reference and with the
//     whole graph;
//   * the C5 state contract: ordered names, explicit successor map, runner
//     metadata, swapped same-shape successor rejection, out-of-order/failed
//     epoch behaviour that the runner can actually observe.
//
// The plan builder is the production adapter function
// deepseek::buildDeepSeekV41ExecutionPlan; the catalog case proves it is wired
// into NativeRequestCatalog for the real generated graph.

#include "tests/boost-test.hpp"
#include "tests/fixtures/test-resource-paths.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-rank-artifact.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/OnnxRuntimeSessionCache.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/native-onnx-entry-extraction.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalPreparationCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeModelRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeOfferAdmission.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPlanner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRunnerPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderRoleWorker.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-generation-feedback.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-whole-region-entry.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-entry-runner.hpp"

#include <onnx/onnx_pb.h>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <cstdlib>
#include <unistd.h>

#include <openssl/evp.h>
#include <openssl/pem.h>

namespace ndnsf::di {
namespace {

constexpr const char* MODEL_NAME = "deepseek-v41-toy";
constexpr const char* MODEL_REVISION = "1bae0e1088993b9b82de08f59de5be5a34e42170";
constexpr const char* ROLE0 = "/deepseek/toy/stage/0";
constexpr const char* ROLE1 = "/deepseek/toy/stage/1";
// The role preparer derives a PIPELINE_RANGE role's layer interval from its
// semantic layer nodes; the name therefore keeps the maintained stage/pipeline
// vocabulary even though a FULL layout owns every layer in one role.
constexpr const char* FULL_ROLE = "/deepseek/toy/pipeline/full";
constexpr const char* PROVIDER_IDENTITY = "/fixture/spec272-deepseek-toy-provider";
constexpr const char* PROVIDER_BOOT_ID = "spec272-deepseek-toy-boot";
constexpr const char* REQUEST_ID = "/fixture/spec272-deepseek-toy";
constexpr const char* REFERENCE_SCHEMA =
  "ndnsf.spec272.deepseek_v41_toy.cpp_reference/1";
// Frozen in tests/fixtures/spec272/generated/facts.json (compare.atol/rtol); the
// exported reference repeats them and the loader rejects any other value.
constexpr double FROZEN_ATOL = 1e-5;
constexpr double FROZEN_RTOL = 1e-5;
constexpr std::int64_t TOY_MAX_SEQ_LEN = 32;

using Ptree = boost::property_tree::ptree;

using Shape = std::vector<std::variant<std::int64_t, std::string>>;
using ndnsf::di::deepseek::DeepSeekV41Facts;
using ndnsf::di::deepseek::DeepSeekV41StateContract;
using ndnsf::di::deepseek::DeepSeekV41ValidRegionKind;

[[noreturn]] void
fail(const std::string& message)
{
  throw std::runtime_error("spec272 deepseek toy: " + message);
}

bool
endsWith(const std::string& value, const std::string& suffix)
{
  return value.size() >= suffix.size() &&
         value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool
startsWith(const std::string& value, const std::string& prefix)
{
  return value.size() >= prefix.size() &&
         value.compare(0, prefix.size(), prefix) == 0;
}

Ptree
readJson(const std::filesystem::path& path)
{
  Ptree tree;
  try {
    boost::property_tree::read_json(path.string(), tree);
  }
  catch (const std::exception& error) {
    fail("cannot parse " + path.string() + ": " + error.what());
  }
  return tree;
}

std::vector<std::int64_t>
int64Array(const Ptree& node)
{
  std::vector<std::int64_t> values;
  for (const auto& item : node)
    values.push_back(item.second.get_value<std::int64_t>());
  return values;
}

std::vector<std::string>
stringArray(const Ptree& node)
{
  std::vector<std::string> values;
  for (const auto& item : node)
    values.push_back(item.second.get_value<std::string>());
  return values;
}

std::int64_t
elementCount(const std::vector<std::int64_t>& shape)
{
  std::int64_t count = 1;
  for (const auto dimension : shape) {
    if (dimension < 0) fail("negative element dimension in reference tensor");
    count *= dimension;
  }
  return count;
}

std::size_t
dtypeWidth(const std::string& dtype)
{
  if (dtype == "float32") return 4;
  if (dtype == "int64") return 8;
  if (dtype == "bool") return 1;
  fail("unsupported reference dtype: " + dtype);
}

std::vector<std::uint8_t>
readFile(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input)
    fail("cannot open fixture file: " + path.string() +
         " (run check_fixture.py --no-rebuild to regenerate the toy generated/ tree)");
  std::vector<char> bytes((std::istreambuf_iterator<char>(input)),
                          std::istreambuf_iterator<char>());
  return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
}

// ---------------------------------------------------------------- reference

struct PortRef
{
  std::string name;
  std::string dtype;
  std::vector<std::int64_t> shape;
};

struct StateRef
{
  std::string input;
  std::string output;
  std::string dtype;
  std::string kind;
  std::vector<std::int64_t> shape;
  // Frozen valid-region rule from facts.json compare.state_rules.
  std::string mode;      // full | exact | prefix_rows | remainder_rows
  std::string cursor;    // cursor output name for prefix/remainder rules
  std::int64_t ratio = 0;
};

/** One reference tensor, already decoded to doubles for comparison. */
struct TensorRef
{
  std::string kind;
  std::string graphOutput;
  std::string refKey;
  std::string dtype;
  std::vector<std::int64_t> shape;
  std::vector<double> values;   // float32/int64/scalar bool promoted to double
};

struct StepRef
{
  std::int64_t step = 0;
  std::vector<std::int64_t> inputIds;
  std::int64_t expectedToken = 0;

  const TensorRef&
  tensorFor(const std::string& graphOutput) const
  {
    for (const auto& tensor : tensors) {
      if (tensor.graphOutput == graphOutput) return tensor;
    }
    fail("reference has no tensor for graph output: " + graphOutput);
  }

  std::vector<TensorRef> tensors;
};

struct ArtifactRef
{
  std::string id;
  std::string file;
  std::string fileSha256;
  std::int64_t layerBegin = 0;
  std::int64_t layerEnd = 0;
  bool hasLogits = false;
  bool hasEpochBoundary = false;
  std::vector<PortRef> inputs;
  std::vector<PortRef> outputs;
  std::vector<StateRef> states;
  std::vector<std::string> nonStateInputs;
  std::vector<std::string> nonStateOutputs;
  std::vector<StepRef> steps;

  const PortRef&
  input(const std::string& name) const
  {
    for (const auto& port : inputs) {
      if (port.name == name) return port;
    }
    fail(id + " has no graph input " + name);
  }

  const PortRef&
  output(const std::string& name) const
  {
    for (const auto& port : outputs) {
      if (port.name == name) return port;
    }
    fail(id + " has no graph output " + name);
  }

  const StateRef&
  stateByInput(const std::string& name) const
  {
    for (const auto& state : states) {
      if (state.input == name) return state;
    }
    fail(id + " has no state input " + name);
  }

  const StateRef&
  stateByOutput(const std::string& name) const
  {
    for (const auto& state : states) {
      if (state.output == name) return state;
    }
    fail(id + " has no state output " + name);
  }

  std::string
  tokenInputName() const
  {
    for (const auto& name : nonStateInputs) {
      if (endsWith(name, ".input_ids")) return name;
    }
    fail(id + " has no input_ids boundary input");
  }
};

struct CaseRef
{
  std::vector<std::int64_t> prompt;
  std::vector<std::int64_t> tokens;
  std::map<std::string, std::vector<StepRef>> stepsByArtifact;
};

struct Reference
{
  std::filesystem::path fixtureRoot;
  std::filesystem::path generatedRoot;
  std::filesystem::path referenceRoot;
  double atol = 0;
  double rtol = 0;
  std::map<std::string, ArtifactRef> artifacts;
  std::map<std::string, CaseRef> cases;

  static Reference
  load(const std::filesystem::path& fixtureRoot)
  {
    Reference reference;
    reference.fixtureRoot = fixtureRoot;
    reference.generatedRoot = fixtureRoot / "generated";
    reference.referenceRoot = reference.generatedRoot / "cpp_reference";
    const auto indexPath = reference.referenceRoot / "index.json";
    if (!std::filesystem::is_regular_file(indexPath)) {
      fail("missing " + indexPath.string() +
           "; run tests/fixtures/spec272/check_fixture.py --no-rebuild first");
    }
    const auto root = readJson(indexPath);
    if (root.get<std::string>("schema", "") != REFERENCE_SCHEMA)
      fail("unexpected C++ reference schema");
    if (root.get<std::string>("byte_order", "") != "little-endian")
      fail("C++ reference is not little-endian");
    reference.atol = root.get<double>("atol");
    reference.rtol = root.get<double>("rtol");
    if (reference.atol != FROZEN_ATOL || reference.rtol != FROZEN_RTOL)
      fail("exported tolerance differs from the frozen fixture contract");

    for (const auto& item : root.get_child("artifacts")) {
      auto artifact = reference.parseArtifact(item.second);
      artifact.id = item.first;
      reference.artifacts.emplace(item.first, std::move(artifact));
    }

    for (const auto& item : root.get_child("cases"))
      reference.cases.emplace(item.first, reference.parseCase(item.second));

    for (const auto& artifact : reference.artifacts) {
      const auto modelPath = reference.generatedRoot / artifact.second.file;
      if (!std::filesystem::is_regular_file(modelPath)) {
        fail("missing generated ONNX artifact: " + modelPath.string() +
             "; run tests/fixtures/spec272/check_fixture.py --no-rebuild first");
      }
    }
    return reference;
  }

private:
  std::vector<std::int64_t>
  symbolicShape(const Ptree& node) const
  {
    auto shape = int64Array(node);
    for (auto& dimension : shape) {
      if (dimension < 0) dimension = -1;  // exported dynamic seq dimension
    }
    return shape;
  }

  std::vector<PortRef>
  parsePorts(const Ptree& node) const
  {
    std::vector<PortRef> ports;
    for (const auto& item : node) {
      PortRef port;
      port.name = item.second.get<std::string>("name");
      port.dtype = item.second.get<std::string>("dtype");
      port.shape = symbolicShape(item.second.get_child("shape"));
      ports.push_back(std::move(port));
    }
    return ports;
  }

  ArtifactRef
  parseArtifact(const Ptree& node) const
  {
    ArtifactRef artifact;
    artifact.file = node.get<std::string>("file");
    artifact.fileSha256 = node.get<std::string>("file_sha256");
    const auto layers = int64Array(node.get_child("layers"));
    if (layers.size() != 2) fail("artifact layer interval is malformed");
    artifact.layerBegin = layers[0];
    artifact.layerEnd = layers[1];
    artifact.hasLogits = node.get<bool>("has_logits");
    artifact.hasEpochBoundary = node.get<bool>("has_epoch_boundary");
    artifact.inputs = parsePorts(node.get_child("inputs"));
    artifact.outputs = parsePorts(node.get_child("outputs"));
    artifact.nonStateInputs = stringArray(node.get_child("non_state_inputs"));
    artifact.nonStateOutputs = stringArray(node.get_child("non_state_outputs"));
    for (const auto& item : node.get_child("state_slots")) {
      StateRef state;
      state.input = item.second.get<std::string>("input");
      state.output = item.second.get<std::string>("output");
      state.dtype = item.second.get<std::string>("dtype");
      state.kind = item.second.get<std::string>("kind");
      state.shape = int64Array(item.second.get_child("shape"));
      const auto& compare = item.second.get_child("compare");
      state.mode = compare.get<std::string>("mode");
      state.cursor = compare.get<std::string>("cursor", "");
      state.ratio = compare.get<std::int64_t>("ratio", 0);
      if (state.mode != "full" && state.mode != "exact" &&
          state.mode != "prefix_rows" && state.mode != "remainder_rows")
        fail("unknown state compare mode: " + state.mode);
      artifact.states.push_back(std::move(state));
    }
    return artifact;
  }

  CaseRef
  parseCase(const Ptree& node) const
  {
    CaseRef result;
    result.prompt = int64Array(node.get_child("prompt"));
    result.tokens = int64Array(node.get_child("tokens"));
    for (const auto& artifactItem : node.get_child("artifacts")) {
      auto& steps = result.stepsByArtifact[artifactItem.first];
      for (const auto& stepItem : artifactItem.second.get_child("steps"))
        steps.push_back(parseStep(stepItem.second));
    }
    return result;
  }

  StepRef
  parseStep(const Ptree& node) const
  {
    StepRef step;
    step.step = node.get<std::int64_t>("step");
    step.inputIds = int64Array(node.get_child("input_ids"));
    step.expectedToken = node.get<std::int64_t>("expected_token");
    const auto relative = node.get<std::string>("bin");
    const auto binPath = referenceRoot / relative;
    auto payload = readFile(binPath);
    const auto expectedSha = node.get<std::string>("bin_sha256");
    const auto digest = nativePlanningDigest(payload.data(), payload.size());
    if (digest != "sha256:" + expectedSha) {
      fail("reference bin digest mismatch: " + binPath.string());
    }
    if (payload.size() != node.get<std::uint64_t>("bin_bytes"))
      fail("reference bin size mismatch: " + binPath.string());

    for (const auto& item : node.get_child("tensors")) {
      TensorRef tensor;
      tensor.kind = item.second.get<std::string>("kind");
      tensor.graphOutput = item.second.get<std::string>("graph_output");
      tensor.refKey = item.second.get<std::string>("ref_key");
      tensor.dtype = item.second.get<std::string>("dtype");
      tensor.shape = int64Array(item.second.get_child("shape"));
      const auto offset = item.second.get<std::uint64_t>("offset");
      const auto bytes = item.second.get<std::uint64_t>("bytes");
      const auto elements = item.second.get<std::uint64_t>("elements");
      const auto width = dtypeWidth(tensor.dtype);
      if (elements != static_cast<std::uint64_t>(elementCount(tensor.shape)) ||
          bytes != elements * width || offset + bytes > payload.size())
        fail("reference tensor descriptor is inconsistent: " + tensor.refKey);
      tensor.values.reserve(elements);
      const auto* base = payload.data() + offset;
      if (tensor.dtype == "float32") {
        for (std::uint64_t index = 0; index < elements; ++index) {
          float value;
          std::memcpy(&value, base + index * width, sizeof(value));
          tensor.values.push_back(value);
        }
      }
      else if (tensor.dtype == "int64") {
        for (std::uint64_t index = 0; index < elements; ++index) {
          std::int64_t value;
          std::memcpy(&value, base + index * width, sizeof(value));
          tensor.values.push_back(static_cast<double>(value));
        }
      }
      else {
        for (std::uint64_t index = 0; index < elements; ++index)
          tensor.values.push_back(base[index] == 0 ? 0.0 : 1.0);
      }
      step.tensors.push_back(std::move(tensor));
    }
    return step;
  }
};

// ---------------------------------------------------------------- fixtures

/** Owns one scratch directory and removes it after the case. */
class ScratchRoot
{
public:
  ScratchRoot()
  {
    auto templ = ndnsf::test::makeTestScratchTemplate("ndnsf-spec272-deepseek-toy");
    std::vector<char> buffer(templ.begin(), templ.end());
    buffer.push_back('\0');
    const char* created = ::mkdtemp(buffer.data());
    if (created == nullptr) fail("cannot create the toy scratch directory");
    m_path = created;
  }

  ~ScratchRoot()
  {
    std::error_code error;
    std::filesystem::remove_all(m_path, error);
  }

  ScratchRoot(const ScratchRoot&) = delete;
  ScratchRoot& operator=(const ScratchRoot&) = delete;

  const std::filesystem::path& path() const { return m_path; }

private:
  std::filesystem::path m_path;
};


// ------------------------------------------------------------ toy facts

/** Per-layer toy schedule, frozen by
 * tests/fixtures/spec272/generate_deepseek_v41_toy.py and repeated by
 * generated/facts.json (layer_schedule). */
struct ToyLayer
{
  const char* attention;
  const char* compression;
  bool engram;
  int kvProducer;          // -1 when the SLOT is not owned by this layer
  int candidateMaskProducer;  // -1 for none
  bool indexSource;
  bool candidateSource;
  bool candidateConsumer;
};

std::vector<ToyLayer>
toySchedule()
{
  return {
    {"SWA", "none", false, -1, -1, false, false, false},
    {"FULL", "ratio2", true, 1, -1, true, false, false},
    {"REUSE", "ratio2", false, 1, -1, false, false, false},
    {"REINDEX", "ratio2", false, 1, -1, true, false, false},
    {"FULL", "ratio1", true, 4, 4, true, true, false},
    {"REUSE", "ratio1", false, 4, 4, false, false, true},
    {"REINDEX", "ratio1", false, 4, 4, true, false, true},
    {"REUSE", "ratio1", false, 4, 4, false, false, true},
  };
}

std::string
slotSuffix(const std::string& name)
{
  // "layer3.window_kv" -> "window_kv"; "engram_tail" is already a suffix.
  const auto dot = name.find('.');
  return dot == std::string::npos ? name : name.substr(dot + 1);
}

std::string
semanticSlotName(const std::string& physicalName, const std::string& rolePrefix)
{
  std::string name = physicalName;
  if (name.rfind(rolePrefix + ".", 0) == 0) name = name.substr(rolePrefix.size() + 1);
  // "layer3.window_kv" stays layer-qualified; "engram_tail" is placed on the
  // highest Engram layer of that role by the caller.
  return name;
}

/** Facts JSON derived from the frozen artifact reference.
 *
 * State slots and their fixed physical shapes are read from the generated
 * reference, so the model facts and the executed artifacts cannot drift.  The
 * attention/compression schedule is the generated toy schedule. */
NativeJson
toyFactsJson(const Reference& reference, bool splitEngramState = true)
{
  const auto schedule = toySchedule();
  const std::vector<std::uint64_t> engramLayers{1, 4};
  // A single-role FULL layout has one physical Engram tail shared by both
  // Engram layers; only the last Engram layer owns its successor.  The PP
  // layout keeps one tail per role, which is what the two exported role
  // artifacts carry.
  const std::vector<std::uint64_t> engramTailLayers =
    splitEngramState ? std::vector<std::uint64_t>{1, 4} : std::vector<std::uint64_t>{4};
  const auto& full = reference.artifacts.at("full");
  NativeJson layers = NativeJson::array();
  for (std::size_t index = 0; index < schedule.size(); ++index) {
    const auto& layer = schedule.at(index);
    const auto prefix = "full.layer" + std::to_string(index) + ".";
    NativeJson slots = NativeJson::array();
    for (const auto& state : full.states) {
      if (state.input.rfind(prefix, 0) != 0) continue;
      const auto suffix = state.input.substr(prefix.size());
      NativeJson slot{{"name", "layer" + std::to_string(index) + "." + suffix},
                      {"dtype", state.dtype},
                      {"shape", state.shape}};
      if (suffix == "window_kv") {
        slot["validRegion"] = NativeJson{{"kind", "window"},
          {"capacity", state.shape.size() > 1 ? state.shape.at(1) : 1}, {"ratio", 0}};
      }
      else if (suffix == "window_cursor" || suffix == "compress_len") {
        slot["validRegion"] = NativeJson{{"kind", "count"}, {"capacity", 1}, {"ratio", 0}};
      }
      else if (suffix == "engram_tail") {
        slot["validRegion"] = NativeJson{{"kind", "prefix-tail"}, {"capacity", 4},
                                          {"ratio", 0}};
      }
      else {
        // compress_kv / index_k / kv_state / score_state are the compression
        // group owner's physical buffers; REUSE/REINDEX layers read them.
        slot["validRegion"] = NativeJson{{"kind", "compressed-group"}, {"capacity", 0},
          {"ratio", index < 4 ? 2 : 1}};
      }
      slots.push_back(std::move(slot));
    }
    if (std::find(engramTailLayers.begin(), engramTailLayers.end(), index) !=
        engramTailLayers.end()) {
      const auto& engram = full.stateByInput("full.engram_tail");
      slots.push_back(NativeJson{
        {"name", "layer" + std::to_string(index) + ".engram_tail"},
        {"dtype", engram.dtype},
        {"shape", engram.shape},
        {"validRegion", NativeJson{{"kind", "prefix-tail"}, {"capacity", 4}, {"ratio", 0}}}});
    }
    layers.push_back(NativeJson{
      {"index", index},
      {"attention", layer.attention},
      {"compression", layer.compression},
      {"engram", layer.engram},
      {"nodes", std::vector<std::string>{"layer" + std::to_string(index) + "/node"}},
      {"kvProducer", layer.kvProducer < 0 ? NativeJson(nullptr) : NativeJson(layer.kvProducer)},
      {"indexKProducer",
       layer.kvProducer < 0 ? NativeJson(nullptr) : NativeJson(layer.kvProducer)},
      {"candidateMaskProducer",
       layer.candidateMaskProducer < 0 ? NativeJson(nullptr)
                                       : NativeJson(layer.candidateMaskProducer)},
      {"indexSource", layer.indexSource},
      {"candidateSource", layer.candidateSource},
      {"candidateConsumer", layer.candidateConsumer},
      {"stateSlots", std::move(slots)}});
  }
  return NativeJson{
    {"schema", DeepSeekV41Facts::SCHEMA},
    {"adapterId", "deepseek-v41"},
    {"modelName", MODEL_NAME},
    {"revision", MODEL_REVISION},
    {"layerCount", schedule.size()},
    {"hiddenSize", 64},
    {"engram", NativeJson{{"layers", engramLayers},
                          {"layout", "engram-token-prefix-v1"}}},
    {"generation", NativeJson{{"tokenInputName", splitEngramState
                                 ? std::string("input_ids")
                                 : std::string("full.input_ids")},
                              {"vocabularySize", 64},
                              {"eosTokenIds", std::vector<std::int64_t>{1}},
                              {"positionInputPolicy", ""},
                              {"maxContextTokens", 32}}},
    {"nonModelInputMaxBytes", 16U << 20},
    {"nonModelInputMaxTensors", 512},
    {"layers", std::move(layers)},
    {"legalWholeLayerCuts", std::vector<std::uint64_t>{4}}};
}

NativeJson mergedFactsJson(const Reference& reference);

/** Facts with the real graph's node ownership injected per layer. */
NativeJson
factsWithNodes(const Reference& reference, const std::vector<std::vector<std::string>>& nodes)
{
  auto facts = mergedFactsJson(reference);
  auto layers = facts.at("layers");
  for (std::size_t index = 0; index < nodes.size(); ++index) {
    layers.at(index)["nodes"] = nodes.at(index);
  }
  facts["layers"] = std::move(layers);
  return facts;
}

/** Model facts of the real two-role export.
 *
 * The generated role graphs declare a window cursor input on every layer but the
 * graph only consumes it on the first layer of each role (the exporter shares one
 * position counter), so the owned count state is declared once per role.  This is
 * the real-model fact the synthetic catalog fixture did not model.
 */
NativeJson
mergedFactsJson(const Reference& reference)
{
  const auto schedule = toySchedule();
  NativeJson layers = NativeJson::array();
  for (std::size_t index = 0; index < schedule.size(); ++index) {
    const auto& layer = schedule.at(index);
    const auto artifactId = index < 4 ? std::string("role0") : std::string("role1");
    const auto& artifact = reference.artifacts.at(artifactId);
    const auto rolePrefix = artifactId;
    NativeJson slots = NativeJson::array();
    for (const auto& state : artifact.states) {
      const auto semantic = semanticSlotName(state.input, rolePrefix);
      std::string suffix;
      if (semantic.rfind("layer", 0) == 0) {
        const auto dot = semantic.find('.');
        if (dot == std::string::npos ||
            semantic.substr(0, dot) != "layer" + std::to_string(index))
          continue;
        suffix = semantic.substr(dot + 1);
      }
      else {
        // The role's single Engram tail is owned by its highest Engram layer.
        const auto owner = artifactId == "role0" ? 1 : 4;
        if (index != static_cast<std::size_t>(owner)) continue;
        suffix = semantic;
      }
      if (suffix == "window_cursor" && index != 0 && index != 4) continue;
      NativeJson slot{{"name", "layer" + std::to_string(index) + "." + suffix},
                      {"dtype", state.dtype},
                      {"shape", state.shape}};
      if (suffix == "window_kv") {
        slot["validRegion"] = NativeJson{{"kind", "window"},
          {"capacity", state.shape.size() > 1 ? state.shape.at(1) : 1}, {"ratio", 0}};
      }
      else if (suffix == "window_cursor" || suffix == "compress_len") {
        slot["validRegion"] = NativeJson{{"kind", "count"}, {"capacity", 1}, {"ratio", 0}};
      }
      else if (suffix == "engram_tail") {
        slot["validRegion"] = NativeJson{{"kind", "prefix-tail"}, {"capacity", 4},
                                          {"ratio", 0}};
      }
      else {
        slot["validRegion"] = NativeJson{{"kind", "compressed-group"}, {"capacity", 0},
          {"ratio", index < 4 ? 2 : 1}};
      }
      slots.push_back(std::move(slot));
    }
    layers.push_back(NativeJson{
      {"index", index},
      {"attention", layer.attention},
      {"compression", layer.compression},
      {"engram", layer.engram},
      {"nodes", std::vector<std::string>{"layer" + std::to_string(index) + "/node"}},
      {"kvProducer", layer.kvProducer < 0 ? NativeJson(nullptr) : NativeJson(layer.kvProducer)},
      {"indexKProducer",
       layer.kvProducer < 0 ? NativeJson(nullptr) : NativeJson(layer.kvProducer)},
      {"candidateMaskProducer",
       layer.candidateMaskProducer < 0 ? NativeJson(nullptr)
                                       : NativeJson(layer.candidateMaskProducer)},
      {"indexSource", layer.indexSource},
      {"candidateSource", layer.candidateSource},
      {"candidateConsumer", layer.candidateConsumer},
      {"stateSlots", std::move(slots)}});
  }
  return NativeJson{
    {"schema", DeepSeekV41Facts::SCHEMA},
    {"adapterId", "deepseek-v41"},
    {"modelName", MODEL_NAME},
    {"revision", MODEL_REVISION},
    {"layerCount", schedule.size()},
    {"hiddenSize", 64},
    {"engram", NativeJson{{"layers", std::vector<std::uint64_t>{1, 4}},
                          {"layout", "engram-token-prefix-v1"}}},
    {"generation", NativeJson{{"tokenInputName", "input_ids"},
                              {"vocabularySize", 64},
                              {"eosTokenIds", std::vector<std::int64_t>{1}},
                              {"positionInputPolicy", ""},
                              {"maxContextTokens", 32}}},
    {"nonModelInputMaxBytes", 16U << 20},
    {"nonModelInputMaxTensors", 512},
    {"layers", std::move(layers)},
    {"legalWholeLayerCuts", std::vector<std::uint64_t>{4}}};
}

// ------------------------------------------------------------ artifact layout

Shape
portShape(const std::vector<std::int64_t>& dimensions)
{
  Shape shape;
  for (const auto dimension : dimensions) {
    if (dimension < 0) shape.emplace_back(std::string("seq"));
    else shape.emplace_back(dimension);
  }
  return shape;
}

NativeAssemblyTensorContractV3
portContract(const PortRef& port)
{
  NativeAssemblyTensorContractV3 contract;
  contract.name = port.name;
  contract.dtype = port.dtype;
  contract.shape = portShape(port.shape);
  return contract;
}

NativeTensorContract
tensorContract(const std::string& name, const std::string& dtype,
               const std::vector<std::int64_t>& shape)
{
  NativeTensorContract contract;
  contract.name = name;
  contract.dtype = dtype;
  for (const auto dimension : shape) contract.shape.push_back(dimension);
  return contract;
}

/** Semantic state slot -> physical artifact state tensor of one role. */
struct RoleStatePlan
{
  std::map<std::string, StateRef> semanticToState;
  std::vector<NativeTensorContract> inputs;
  std::vector<NativeTensorContract> outputs;
};

RoleStatePlan
roleStatePlan(const DeepSeekV41Facts& facts, const ArtifactRef& artifact,
              const std::string& rolePrefix, std::uint64_t layerBegin,
              std::uint64_t layerEnd)
{
  RoleStatePlan plan;
  // Map each physical state tensor back to its facts semantic slot.  The
  // Engram tail is shared per role and sits on the highest Engram layer.
  std::uint64_t highestEngram = 0;
  for (std::uint64_t layer = layerBegin; layer < layerEnd; ++layer)
    if (facts.layerAt(layer).engram) highestEngram = layer;
  for (const auto& state : artifact.states) {
    auto semantic = semanticSlotName(state.input, rolePrefix);
    if (semantic == "engram_tail")
      semantic = "layer" + std::to_string(highestEngram) + ".engram_tail";
    plan.semanticToState.emplace(semantic, state);
  }
  for (std::uint64_t layer = layerBegin; layer < layerEnd; ++layer) {
    for (const auto& slot : facts.layerAt(layer).stateSlots) {
      const auto found = plan.semanticToState.find(slot.name);
      if (found == plan.semanticToState.end())
        fail("artifact " + artifact.id + " has no state for '" + slot.name + "'");
      plan.inputs.push_back(tensorContract(found->second.input, found->second.dtype,
                                           found->second.shape));
      plan.outputs.push_back(tensorContract(found->second.output, found->second.dtype,
                                            found->second.shape));
    }
  }
  return plan;
}

std::string digestOf(const std::string& value);

/** Role contract used by the plan builder and the whole-region binder. */
NativeSelectionRoleV3
roleFromArtifact(const ArtifactRef& artifact, const std::string& roleName,
                 std::uint64_t layerBegin, std::uint64_t layerEnd,
                 const std::vector<std::pair<std::string, std::string>>& renames = {},
                 const bool dropEpochInputs = false)
{
  const auto rename = [&renames] (const std::string& name) {
    for (const auto& item : renames)
      if (item.first == name) return item.second;
    return name;
  };
  NativeSelectionRoleV3 role;
  role.role = roleName;
  role.selectedRole = roleName;
  role.rank = 0;
  role.layerBegin = layerBegin;
  role.layerEnd = layerEnd;
  role.backend = "onnxruntime-cpu";
  role.backendAbi = "onnxruntime-1-cpu";
  role.adapterId = "deepseek-v41";
  role.adapterVersion = "1";
  role.roleKind = "COMPONENT_SET";
  role.precision = "fp32";
  role.quantization = "none";
  role.layout = "native";
  role.padding = "none";
  role.maxSourceBytes = 64U << 20;
  role.maxAssembledBytes = 64U << 20;
  role.maxNodes = 16;
  role.graphDigest = digestOf("graph|" + artifact.id);
  role.artifactDigest = digestOf("artifact|" + artifact.id);
  role.recipeDigest = digestOf("recipe|" + artifact.id);
  role.modelManifestDigest = digestOf("manifest|" + artifact.id);
  role.artifactProfileDigest = digestOf("profile|" + artifact.id);
  role.canonicalInitializerDigest = digestOf("initializer|" + artifact.id);
  role.adapterDescriptorDigest = digestOf("adapter|" + artifact.id);
  role.assemblerDescriptorDigest = digestOf("assembler|" + artifact.id);
  for (const auto& port : artifact.inputs) {
    if (dropEpochInputs && port.name.find(".epoch_input.") != std::string::npos) continue;
    auto contract = portContract(port);
    contract.name = rename(contract.name);
    role.expectedInputs.push_back(std::move(contract));
  }
  for (const auto& port : artifact.outputs) {
    auto contract = portContract(port);
    contract.name = rename(contract.name);
    role.expectedOutputs.push_back(std::move(contract));
  }
  return role;
}

std::string
digestOf(const std::string& value)
{
  return nativePlanningDigest(value);
}

NativeSplitCandidate
candidateForLayout(const std::vector<NativeSelectionRoleV3>& roles,
                   const std::vector<RoleStatePlan>& statePlans,
                   const std::vector<std::string>& crossTensors,
                   const std::string& modelName = MODEL_NAME,
                   const std::string& revision = MODEL_REVISION)
{
  NativeSplitCandidate candidate;
  candidate.source = "PRE_SPLIT";
  candidate.splitter.name = "native-deepseek-v41-split";
  candidate.splitter.version = "1";
  candidate.splitter.configurationDigest = digestOf("splitter");
  candidate.model = fixture::completeModel(
    {modelName, digestOf("content|" + modelName), digestOf("semantics|" + modelName),
     digestOf("graph|" + modelName), "onnx", "fp32", "deepseek-v41", "1"});
  candidate.model.sourceRevision = revision;
  candidate.graphDigest = candidate.model.graphDigest;
  candidate.executionPlan.roles = {roles.front().role};
  if (roles.size() > 1)
    candidate.executionPlan.roles.push_back(roles.back().role);
  candidate.crossPartitionTensors = crossTensors;
  std::vector<std::string> tensors = crossTensors;
  if (!tensors.empty()) {
    candidate.executionPlan.dependencies.push_back(NativeDependencySpec{
      {candidate.executionPlan.roles.front()}, {candidate.executionPlan.roles.back()},
      "deepseek-v41-stage-handoff", "/NDNSF/DI/DeepSeekV41/Pipeline",
      "/NDNSF/DI/DeepSeekV41/Pipeline/{sessionId}/{producerRole}/{sequence}", 1, 0,
      tensors});
  }
  for (std::size_t index = 0; index < roles.size(); ++index) {
    auto candidateRole = roles.at(index).role;
    // The plan template is expanded per selected role by the catalog, so its
    // step unit ids are the *stage* roles; here stage and selected role are the
    // same, as the whole-region binder expects.
    candidate.artifactsByRole[candidateRole] = {digestOf("artifact|" + candidateRole)};
    candidate.fragmentsByRole[candidateRole] = digestOf("fragment|" + candidateRole);
    candidate.requirementsByRole[candidateRole] = NativeRoleResourceRequirement{
      {"onnxruntime"}, 1, 1, 0, 1, 0, 1.1};
    candidate.roleStateInputsByRole[candidateRole] = statePlans.at(index).inputs;
    candidate.roleStateOutputsByRole[candidateRole] = statePlans.at(index).outputs;
  }
  return candidate;
}


/** Copies one generated ONNX artifact into the whole-region `model.onnx` anchor. */
class ArtifactFixture
{
public:
  ArtifactFixture(const Reference& reference, const std::string& id,
                  const std::filesystem::path& scratch)
    : m_meta(reference.artifacts.at(id))
  {
    m_root = scratch / id;
    std::filesystem::create_directories(m_root);
    m_path = m_root / "model.onnx";
    const auto source = reference.generatedRoot / m_meta.file;
    std::error_code error;
    std::filesystem::copy_file(source, m_path,
      std::filesystem::copy_options::overwrite_existing, error);
    if (error) fail("cannot copy " + source.string() + ": " + error.message());
    const auto wire = readFile(m_path);
    m_digest = nativePlanningDigest(wire.data(), wire.size());
    if (m_digest != "sha256:" + m_meta.fileSha256)
      fail("generated ONNX digest differs from the exported reference for " + id);
  }

  const ArtifactRef& meta() const { return m_meta; }
  const std::filesystem::path& path() const { return m_path; }
  const std::string& digest() const { return m_digest; }

private:
  const ArtifactRef& m_meta;
  std::filesystem::path m_root;
  std::filesystem::path m_path;
  std::string m_digest;
};

// ------------------------------------------------------------ runner wiring

NativeSelectionProjectionV3
projectionFor(const NativeSelectionRoleV3& role, const NativeExecutionPlan& plan,
              const DeepSeekV41StateContract& states, const std::string& tokenInputName,
              bool terminal, std::uint64_t attempt)
{
  NativeSelectionProjectionV3 projection;
  projection.provider = PROVIDER_IDENTITY;
  projection.requestId = REQUEST_ID;
  projection.attempt = attempt;
  projection.planCoreDigest = digestOf("plan-core|" + role.role);
  projection.planDigest = digestOf("plan|" + role.role);
  projection.ackClosedDigest = digestOf("ack");
  projection.offerDigest = digestOf("offer");
  projection.securityPolicySnapshotDigest = digestOf("security");
  projection.deadlineMs = 120000;
  projection.selectedRole = role;
  projection.assembly = role;
  projection.executionRole.roleId = role.selectedRole;
  projection.executionRole.stageId = plan.stageLayout.front().stageId;
  projection.executionRole.layerBegin = role.layerBegin;
  projection.executionRole.layerEnd = role.layerEnd;
  projection.executionRole.backend = role.backend;
  projection.executionRole.adapterId = role.adapterId;
  projection.executionRole.adapterVersion = role.adapterVersion;
  projection.dataflow.role = role.role;
  projection.dataflow.requestId = projection.requestId;
  projection.dataflow.attempt = projection.attempt;
  projection.dataflow.planDigest = projection.planDigest;
  projection.dataflow.dataflowDigest = digestOf("dataflow|" + role.role);
  projection.dataflow.terminalResponseOwner = terminal;
  projection.deviceBinding.mode = "CPU";
  projection.deviceBinding.provider = projection.provider;
  projection.deviceBinding.role = role.role;
  projection.deviceBinding.offerDigest = projection.offerDigest;
  projection.deviceBinding.topologyProfileDigest = digestOf("topology");
  projection.deviceBinding.resourceSnapshotDigest = digestOf("resources");
  projection.deviceBinding.resourceSequence = 1;
  projection.deviceBinding.sharingPolicy = "EXCLUSIVE_ROLE";
  auto& generation = projection.generationContract;
  generation.enabled = true;
  generation.mode = "automatic";
  generation.maxGeneratedTokens = 3;
  generation.tokenInputName = tokenInputName;
  generation.stateInputNames = states.stateInputNames;
  generation.stateOutputNames = states.stateOutputNames;
  generation.stateSuccessorMap = states.stateSuccessorMap;
  projection.plan = plan;
  return projection;
}

NativeModelRunnerSpec
runnerSpec(const ArtifactRef& meta, const std::filesystem::path& modelPath,
           const std::string& modelDigest, const NativeSelectionRoleV3& role)
{
  NativeModelRunnerSpec spec;
  spec.role = role.selectedRole;
  spec.kind = "onnx";
  spec.backend = role.backend;
  spec.path = modelPath.string();
  spec.metadata["assembledModelDigest"] = modelDigest;
  spec.metadata["providerIdentity"] = PROVIDER_IDENTITY;
  spec.metadata["providerBootId"] = PROVIDER_BOOT_ID;
  spec.metadata["residentSession"] = "true";
  spec.metadata["graphDigest"] = modelDigest;
  spec.metadata["canonicalInitializerDigest"] = digestOf("initializer|" + meta.id);
  spec.metadata["recipeDigest"] = digestOf("recipe|" + meta.id);
  spec.metadata["backendAbi"] = "onnxruntime-1-cpu";
  return spec;
}

RegistryNativeModelRunnerFactory&
sharedRunnerFactory()
{
  static auto* cache = new OnnxRuntimeSessionCache(
    OnnxRuntimeSessionCache::Config{std::chrono::milliseconds(600000), 8});
  static auto* factory = [] (OnnxRuntimeSessionCache* shared) {
    auto* created = new RegistryNativeModelRunnerFactory();
    registerOnnxRuntimeBackend(*created, std::shared_ptr<OnnxRuntimeSessionCache>(
      shared, [] (OnnxRuntimeSessionCache*) {}));
    return created;
  }(cache);
  return *factory;
}

std::filesystem::path
toyFixtureRoot()
{
  return ndnsf::test::testFixturePath("spec272/README.md").parent_path();
}

/** Admit one role artifact through the production whole-region path. */
struct PreparedRole
{
  const ArtifactRef* meta = nullptr;
  NativeSelectionRoleV3 role;
  NativeExecutionPlan plan;
  DeepSeekV41StateContract states;
  NativeModelRunnerSpec spec;
  std::shared_ptr<NativeModelRunner> runner;
};

std::unique_ptr<PreparedRole>
prepareRole(const ArtifactRef& meta, const std::filesystem::path& modelPath,
            const std::string& modelDigest, const NativeSelectionRoleV3& role,
            const NativeExecutionPlan& plan, const DeepSeekV41StateContract& states,
            const std::string& tokenInputName, bool terminal, std::uint64_t attempt,
            const std::filesystem::path& scratch)
{
  auto prepared = std::make_unique<PreparedRole>();
  prepared->meta = &meta;
  prepared->role = role;
  prepared->plan = plan;
  prepared->states = states;
  auto projection = projectionFor(role, plan, states, tokenInputName, terminal, attempt);
  prepared->spec = runnerSpec(meta, modelPath, modelDigest, role);
  if (!detail::bindNativeWholeRegionEntry(projection, prepared->spec))
    fail("role " + role.role + " did not bind as a whole-region entry");
  const NativeRunnerPreparationContext context{
    PROVIDER_IDENTITY, PROVIDER_BOOT_ID, 1234, scratch.string()};
  bindNativeRunnerPreparationContext(prepared->spec, projection, context);
  prepared->runner = sharedRunnerFactory().create(prepared->spec);
  if (!prepared->runner) fail("runner factory returned no runner for " + role.role);
  return prepared;
}

// ------------------------------------------------------------ execution

TensorBundle
int64Input(const std::string& name, const std::vector<std::int64_t>& shape,
           const std::vector<std::int64_t>& values)
{
  if (elementCount(shape) != static_cast<std::int64_t>(values.size()))
    fail("int64 input shape does not match its values: " + name);
  NamedTensor tensor;
  tensor.name = name;
  tensor.elementType = TensorElementType::Int64;
  tensor.shape = shape;
  tensor.payload.resize(values.size() * sizeof(std::int64_t));
  std::memcpy(tensor.payload.data(), values.data(), tensor.payload.size());
  return makeEncodedTensorBundle(name, {std::move(tensor)});
}

TensorBundle
rebrand(const NamedTensor& tensor, const std::string& name)
{
  NamedTensor copy = tensor;
  copy.name = name;
  return makeEncodedTensorBundle(name, {std::move(copy)});
}

NamedTensor
decodeSingle(const TensorBundle& bundle, const std::string& what)
{
  const auto views = decodeTensorBundleViews(bundle);
  if (views.size() != 1) fail(what + " is not a single-tensor bundle");
  NamedTensor tensor;
  tensor.name = views.front().name;
  tensor.elementType = views.front().elementType;
  tensor.shape = views.front().shape;
  tensor.payload.assign(views.front().payload.begin(), views.front().payload.end());
  return tensor;
}

NamedTensor
namedOutput(const std::map<std::string, TensorBundle>& outputs, const std::string& scope)
{
  const auto found = outputs.find(scope);
  if (found == outputs.end()) fail("runner did not return output scope " + scope);
  return decodeSingle(found->second, scope);
}

std::vector<double>
floatValues(const NamedTensor& tensor)
{
  if (tensor.elementType != TensorElementType::Float32 || tensor.shape.empty())
    fail("expected a dense float32 tensor: " + tensor.name);
  const auto count = static_cast<std::size_t>(elementCount(tensor.shape));
  if (tensor.payload.size() != count * sizeof(float))
    fail("float32 payload size mismatch: " + tensor.name);
  std::vector<double> values(count);
  for (std::size_t index = 0; index < count; ++index) {
    float value;
    std::memcpy(&value, tensor.payload.data() + index * sizeof(float), sizeof(value));
    values[index] = value;
  }
  return values;
}

std::vector<double>
int64Values(const NamedTensor& tensor)
{
  if (tensor.elementType != TensorElementType::Int64 ||
      tensor.payload.size() != static_cast<std::size_t>(elementCount(tensor.shape)) *
                               sizeof(std::int64_t))
    fail("expected a dense int64 tensor: " + tensor.name);
  const auto count = static_cast<std::size_t>(elementCount(tensor.shape));
  std::vector<double> values(count);
  for (std::size_t index = 0; index < count; ++index) {
    std::int64_t value;
    std::memcpy(&value, tensor.payload.data() + index * sizeof(value), sizeof(value));
    values[index] = static_cast<double>(value);
  }
  return values;
}

bool
sameInfinite(double left, double right)
{
  return std::isinf(left) && std::isinf(right) &&
         std::signbit(left) == std::signbit(right);
}

struct NumericStats
{
  std::uint64_t elements = 0;
  std::uint64_t failures = 0;
  double maxAbs = 0;
  std::string firstFailure;

  void
  merge(const NumericStats& other)
  {
    elements += other.elements;
    failures += other.failures;
    maxAbs = std::max(maxAbs, other.maxAbs);
    if (firstFailure.empty()) firstFailure = other.firstFailure;
  }
};

class Comparator
{
public:
  Comparator(const Reference& reference, NumericStats& stats)
    : m_atol(reference.atol), m_rtol(reference.rtol), m_stats(stats)
  {
  }

  NumericStats
  floats(const std::string& what, const std::vector<double>& actual,
         const std::vector<double>& expected, std::size_t count)
  {
    NumericStats stats;
    if (actual.size() < count || expected.size() < count)
      fail(what + ": tensor is shorter than the compared region");
    stats.elements = count;
    for (std::size_t index = 0; index < count; ++index) {
      const auto a = actual[index];
      const auto r = expected[index];
      if (!std::isfinite(a) || !std::isfinite(r)) {
        if (sameInfinite(a, r)) continue;
        ++stats.failures;
        if (stats.firstFailure.empty())
          stats.firstFailure = what + "[" + std::to_string(index) + "] actual=" +
                               std::to_string(a) + " reference=" + std::to_string(r);
        continue;
      }
      const auto difference = std::abs(a - r);
      const auto allowed = m_atol + m_rtol * std::abs(r);
      stats.maxAbs = std::max(stats.maxAbs, difference);
      if (difference > allowed) {
        ++stats.failures;
        if (stats.firstFailure.empty())
          stats.firstFailure = what + "[" + std::to_string(index) + "] actual=" +
                               std::to_string(a) + " reference=" + std::to_string(r);
      }
    }
    m_stats.merge(stats);
    return stats;
  }

  NumericStats
  discretes(const std::string& what, const std::vector<double>& actual,
            const std::vector<double>& expected)
  {
    NumericStats stats;
    if (actual.size() != expected.size())
      fail(what + ": discrete tensor size differs from its reference");
    stats.elements = actual.size();
    for (std::size_t index = 0; index < actual.size(); ++index) {
      if (actual[index] != expected[index]) {
        ++stats.failures;
        if (stats.firstFailure.empty())
          stats.firstFailure = what + "[" + std::to_string(index) + "] actual=" +
                               std::to_string(actual[index]) + " reference=" +
                               std::to_string(expected[index]);
      }
    }
    m_stats.merge(stats);
    return stats;
  }

private:
  double m_atol;
  double m_rtol;
  NumericStats& m_stats;
};

void
checkDtypeShape(const NamedTensor& actual, const std::string& dtype,
                const std::vector<std::int64_t>& shape, const std::string& what)
{
  const auto expectedType = dtype == "float32" ? TensorElementType::Float32 :
    (dtype == "int64" ? TensorElementType::Int64 : TensorElementType::Bool);
  BOOST_CHECK_MESSAGE(actual.elementType == expectedType,
                      what << " dtype is not " << dtype);
  BOOST_CHECK_MESSAGE(actual.shape == shape,
                      what << " shape is not the frozen artifact shape");
}

std::int64_t
argmaxLastToken(const NamedTensor& logits)
{
  if (logits.shape.size() != 3 || logits.shape[0] != 1)
    fail("logits tensor is not [1,seq,vocab]: " + logits.name);
  const auto seq = logits.shape[1];
  const auto vocab = logits.shape[2];
  const auto values = floatValues(logits);
  const auto start = static_cast<std::size_t>((seq - 1) * vocab);
  std::size_t best = 0;
  for (std::size_t index = 1; index < static_cast<std::size_t>(vocab); ++index)
    if (values[start + index] > values[start + best]) best = index;
  return static_cast<std::int64_t>(best);
}

using StepOutputs = std::map<std::string, NamedTensor>;
using PassOutputs = std::map<std::int64_t, StepOutputs>;

std::vector<std::string>
stateInputNames(const ArtifactRef& meta)
{
  std::vector<std::string> names;
  for (const auto& state : meta.states) names.push_back(state.input);
  return names;
}

std::vector<std::string>
nonStateInputs(const ArtifactRef& meta)
{
  std::set<std::string> state;
  for (const auto& value : meta.states) state.insert(value.input);
  std::vector<std::string> names;
  for (const auto& name : meta.nonStateInputs)
    if (state.count(name) == 0) names.push_back(name);
  return names;
}

/** Map one reference output name to the executed artifact port name. */
std::string
executedOutputName(const std::string& referenceName,
                   const std::vector<std::pair<std::string, std::string>>& renames)
{
  for (const auto& item : renames)
    if (item.first == referenceName) return item.second;
  return referenceName;
}

PassOutputs
runPass(const PreparedRole& artifact, const std::string& sessionId, bool streaming,
        const CaseRef& implementation, const PassOutputs* handoffPass = nullptr,
        const std::vector<std::pair<std::string, std::string>>& renames = {},
        const std::map<std::string, TensorBundle>& fixedGraphInputs = {})
{
  const auto& meta = *artifact.meta;
  const auto& steps = implementation.stepsByArtifact.at(meta.id);
  std::set<std::string> observed;
  for (const auto& state : meta.states) observed.insert(state.output);
  for (const auto& name : meta.nonStateOutputs) observed.insert(name);
  PassOutputs pass;
  for (std::size_t index = 0; index < steps.size(); ++index) {
    const auto& step = steps.at(index);
    const auto epoch = static_cast<std::uint64_t>(step.step);
    const StepOutputs* previous = index == 0 ? nullptr : &pass.at(step.step - 1);
    const StepOutputs* handoff = nullptr;
    if (handoffPass != nullptr) {
      const auto found = handoffPass->find(step.step);
      if (found == handoffPass->end())
        fail("epoch handoff has no step " + std::to_string(step.step));
      handoff = &found->second;
    }
    RoleExecutionContext context;
    context.sessionId = sessionId;
    for (const auto& [name, bundle] : fixedGraphInputs)
      context.inputsByScope.emplace(name, bundle);
    context.role = artifact.role.selectedRole;
    context.requestId = REQUEST_ID;
    context.providerBootId = PROVIDER_BOOT_ID;
    context.attemptEpoch = 1;
    context.inferenceEpoch = epoch;
    context.streamingStateExecution = streaming;
    const auto active = std::find_if(artifact.plan.steps.begin(), artifact.plan.steps.end(),
      [&artifact] (const auto& step) {
        return step.unitId == artifact.role.selectedRole &&
               step.operation == "CALL_SUBGRAPH";
      });
    if (active == artifact.plan.steps.end())
      fail("role plan has no CALL step for " + artifact.role.selectedRole);
    context.activeStep =
      std::make_shared<const NativeExecutionStepSpec>(*active);
    context.roleSteps =
      std::make_shared<const std::vector<NativeExecutionStepSpec>>(artifact.plan.steps);
    const auto token = executedOutputName(meta.tokenInputName(), renames);
    context.stepInputsBySlot.emplace(token,
      int64Input(token, {1, static_cast<std::int64_t>(step.inputIds.size())},
                 step.inputIds));
    for (const auto& name : nonStateInputs(meta)) {
      if (name == meta.tokenInputName()) continue;
      std::string wanted;
      const auto marker = name.rfind(".epoch_input.");
      if (marker != std::string::npos)
        wanted = ".epoch_output." +
                 name.substr(marker + std::string(".epoch_input.").size());
      if (handoff == nullptr) fail(meta.id + " needs an epoch handoff");
      bool matched = false;
      for (const auto& item : *handoff) {
        if ((!wanted.empty() && endsWith(item.first, wanted)) || item.first == name) {
          context.stepInputsBySlot.emplace(name, rebrand(item.second, name));
          matched = true;
          break;
        }
      }
      if (!matched) fail("epoch handoff has no tensor for input " + name);
    }
    if (previous != nullptr) {
      for (const auto& state : meta.states) {
        const auto found = previous->find(state.output);
        if (found == previous->end())
          fail("previous epoch has no state output " + state.output);
        context.stepInputsBySlot.emplace(state.input, rebrand(found->second, state.input));
      }
    }
    std::map<std::string, TensorBundle> outputs;
    try {
      outputs = artifact.runner->run(context);
    }
    catch (const std::exception& error) {
      fail("runner failed at " + meta.id + " step " + std::to_string(step.step) + ": " +
           error.what());
    }
    StepOutputs produced;
    for (const auto& name : observed) {
      const auto executed = executedOutputName(name, renames);
      const auto found = outputs.find(executed);
      if (found == outputs.end()) {
        std::string keys;
        for (const auto& item : outputs) {
          if (keys.size() > 400) break;
          keys += item.first + ',';
        }
        fail(meta.id + " step " + std::to_string(step.step) + " has no executed tensor " +
             executed + " (available: " + keys + ")");
      }
      produced.emplace(name, namedOutput(outputs, executed));
    }
    pass.emplace(step.step, std::move(produced));
    // Token agreement is a separate claim from numerical agreement.
    std::string logitsName;
    for (const auto& name : meta.nonStateOutputs)
      if (endsWith(name, ".logits")) logitsName = name;
    if (!logitsName.empty()) {
      const auto actual = argmaxLastToken(pass.at(step.step).at(logitsName));
      BOOST_CHECK_MESSAGE(actual == step.expectedToken,
                          meta.id << " step " << step.step << " greedy token " << actual
                          << " != reference " << step.expectedToken);
      BOOST_CHECK_EQUAL(actual,
        implementation.tokens.at(static_cast<std::size_t>(step.step)));
    }
  }
  if (!streaming) artifact.runner->releaseSessionState(sessionId);
  return pass;
}

// ------------------------------------------------------------ comparison

NumericStats
compareStep(const PreparedRole& artifact, const StepRef& step, const StepOutputs& outputs,
            Comparator& comparator,
            const std::vector<std::pair<std::string, std::string>>& renames)
{
  const auto& meta = *artifact.meta;
  const auto label = meta.id + " step " + std::to_string(step.step);
  NumericStats stats;
  for (const auto& reference : step.tensors) {
    // The pass stores tensors under their reference names; the executed name only
    // selects which runner output was decoded.
    const auto name = reference.graphOutput;
    const auto found = outputs.find(name);
    if (found == outputs.end()) fail(label + " has no executed tensor " + name);
    const auto& actual = found->second;
    checkDtypeShape(actual, reference.dtype, reference.shape, label + " " + name);
    const auto* state = [&] () -> const StateRef* {
      for (const auto& candidate : meta.states)
        if (candidate.output == reference.graphOutput) return &candidate;
      return nullptr;
    }();
    if (state != nullptr && state->mode == "exact") {
      stats.merge(comparator.discretes(label + " " + name, int64Values(actual),
                                       reference.values));
      continue;
    }
    std::size_t compared = reference.values.size();
    if (state != nullptr &&
        (state->mode == "prefix_rows" || state->mode == "remainder_rows")) {
      const auto cursor = static_cast<std::int64_t>(
        int64Values(outputs.at(state->cursor)).front());
      const std::int64_t rows = state->mode == "prefix_rows"
        ? std::min<std::int64_t>(cursor, state->shape.at(1))
        : cursor % state->ratio;
      const auto rowWidth = static_cast<std::int64_t>(elementCount(state->shape)) /
                            (state->shape.at(0) * state->shape.at(1));
      compared = static_cast<std::size_t>(rows * rowWidth);
      BOOST_CHECK_LE(compared, reference.values.size());
    }
    if (actual.elementType == TensorElementType::Int64) {
      stats.merge(comparator.discretes(label + " " + name, int64Values(actual),
                                       reference.values));
    }
    else {
      stats.merge(comparator.floats(label + " " + name, floatValues(actual),
                                    reference.values, compared));
    }
  }
  BOOST_TEST_MESSAGE("spec272 compare " << label << ": elements=" << stats.elements
                     << " max|a-r|=" << stats.maxAbs << " failures=" << stats.failures);
  return stats;
}

void
reportStats(const std::string& what, const NumericStats& stats)
{
  BOOST_TEST_MESSAGE("spec272 execution " << what << ": elements=" << stats.elements
                     << " failures=" << stats.failures
                     << " max|a-r|=" << stats.maxAbs);
}

// ------------------------------------------------------------ real catalog graph

constexpr const char* RENAMED_H = "role1.epoch_input.h";
constexpr const char* RENAMED_PRE_MIX = "role1.epoch_input.pre_mix";
constexpr const char* SHARED_TOKEN = "input_ids";

class ScratchCopy
{
public:
  ScratchCopy(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes)
    : m_path(path)
  {
    std::ofstream output(m_path, std::ios::binary);
    if (!output) fail("cannot write " + m_path.string());
    output.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
  }
  const std::filesystem::path& path() const { return m_path; }

private:
  std::filesystem::path m_path;
};

void
renameTensor(onnx::ModelProto& model, const std::string& from, const std::string& to)
{
  auto* graph = model.mutable_graph();
  for (int index = 0; index < graph->input_size(); ++index)
    if (graph->input(index).name() == from) graph->mutable_input(index)->set_name(to);
  for (int index = 0; index < graph->output_size(); ++index)
    if (graph->output(index).name() == from) graph->mutable_output(index)->set_name(to);
  for (auto& node : *graph->mutable_node()) {
    for (auto& input : *node.mutable_input())
      if (input == from) input = to;
    for (auto& output : *node.mutable_output())
      if (output == from) output = to;
  }
}

/** Layer owner encoded in one graph output tensor name. */
std::uint64_t
outputOwnerLayer(const std::string& name, std::uint64_t layerBegin,
                 std::uint64_t layerEnd, std::uint64_t highestEngram)
{
  const auto layerMarker = name.find(".layer");
  if (layerMarker != std::string::npos) {
    const auto digits = std::string(name.begin() + layerMarker + 6, name.end());
    return static_cast<std::uint64_t>(std::stoull(digits));
  }
  const auto diag = name.find(".diag.L");
  if (diag != std::string::npos) {
    const auto digits = std::string(name.begin() + diag + 7, name.end());
    return static_cast<std::uint64_t>(std::stoull(digits));
  }
  if (endsWith(name, "engram_tail.next")) return highestEngram;
  if (name.find("epoch_output.") != std::string::npos ||
      name.find("epoch_input.") != std::string::npos)
    return layerEnd - 1;
  if (endsWith(name, "logits")) return layerEnd - 1;
  fail("cannot derive the owning layer of graph output '" + name + "'");
}

/** Explicit semantic node ownership of one role artifact.
 *
 * The maintained exporter appends every state successor `Identity` at the graph
 * tail.  Ordinal order therefore cannot express layer ownership; this derives it
 * from the output tensor names and the producer ordinals, which is exactly the
 * explicit mapping the catalog now accepts. */
struct RoleOwnership
{
  std::map<std::uint64_t, std::uint64_t> layerByOrdinal;
  std::vector<std::vector<std::uint64_t>> ordinalsByLayer;
};

RoleOwnership
roleOwnership(const onnx::ModelProto& model, std::uint64_t layerBegin,
              std::uint64_t layerEnd, std::uint64_t highestEngram)
{
  const auto& graph = model.graph();
  std::map<std::string, std::uint64_t> producer;
  for (int index = 0; index < graph.node_size(); ++index)
    for (const auto& output : graph.node(index).output())
      producer.emplace(output, static_cast<std::uint64_t>(index));
  std::set<std::string> outputs;
  for (const auto& output : graph.output()) outputs.insert(output.name());
  std::map<std::uint64_t, std::uint64_t> outputOwner;
  std::map<std::uint64_t, std::uint64_t> anchorMax;
  std::uint64_t firstTail = std::numeric_limits<std::uint64_t>::max();
  for (int index = 0; index < graph.node_size(); ++index) {
    const auto& node = graph.node(index);
    if (node.op_type() != "Identity" || node.output_size() != 1 ||
        outputs.count(node.output(0)) == 0)
      continue;
    const auto ordinal = static_cast<std::uint64_t>(index);
    const auto owner = outputOwnerLayer(node.output(0), layerBegin, layerEnd,
                                        highestEngram);
    if (owner < layerBegin || owner >= layerEnd)
      fail("graph output '" + node.output(0) + "' maps to a foreign layer");
    outputOwner.emplace(ordinal, owner);
    firstTail = std::min(firstTail, ordinal);
    if (node.input_size() != 1) fail("tail output Identity has no single input");
    const auto produced = producer.find(node.input(0));
    if (produced == producer.end())
      fail("graph output '" + node.output(0) + "' input has no producer node");
    auto& anchor = anchorMax[owner];
    anchor = std::max(anchor, produced->second);
    anchor = std::max(anchor, ordinal);
  }
  if (firstTail == std::numeric_limits<std::uint64_t>::max())
    fail("role artifact has no graph-output Identity node");
  RoleOwnership result;
  result.ordinalsByLayer.resize(static_cast<std::size_t>(layerEnd - layerBegin));
  // In-layer ordinals are assigned by the per-layer producer anchors; tail
  // output nodes use their name-derived owner.
  std::uint64_t previousAnchor = 0;
  bool first = true;
  std::map<std::uint64_t, std::uint64_t> anchorByLayer;
  for (std::uint64_t layer = layerBegin; layer < layerEnd; ++layer) {
    const auto found = anchorMax.find(layer);
    if (found == anchorMax.end()) fail("layer has no observable output anchor");
    anchorByLayer.emplace(layer, found->second);
  }
  for (std::uint64_t ordinal = 0; ordinal < firstTail; ++ordinal) {
    std::uint64_t owner = layerEnd;
    for (const auto& [layer, anchor] : anchorByLayer)
      if (ordinal <= anchor) { owner = layer; break; }
    if (owner == layerEnd)
      fail("in-layer node " + std::to_string(ordinal) + " has no layer owner");
    (void)previousAnchor;
    (void)first;
    result.layerByOrdinal.emplace(ordinal, owner);
  }
  for (const auto& [ordinal, owner] : outputOwner) {
    if (ordinal < firstTail) fail("tail output Identity is not at the graph tail");
    result.layerByOrdinal.emplace(ordinal, owner);
  }
  for (const auto& [ordinal, owner] : result.layerByOrdinal)
    result.ordinalsByLayer.at(static_cast<std::size_t>(owner - layerBegin)).push_back(ordinal);
  return result;
}

struct MergedToySource
{
  std::vector<std::uint8_t> bytes;
  NativeJson nodeMapping = NativeJson::object();
  NativeJson facts;
};

/** Merge the two independently exported role artifacts into the one original
 * graph the production catalog describes.
 *
 * The two role files carry the same source tensors under role-local names, so a
 * merged source must rename exactly the boundary that production shares: the
 * stage handoff (role0's epoch outputs become role1's epoch inputs) and the
 * request token input.  Nothing else is rewritten; all weights, nodes and state
 * tensors keep their exported identity. */
MergedToySource
mergeToyArtifacts(const Reference& reference, const std::filesystem::path& generated)
{
  onnx::ModelProto role0;
  onnx::ModelProto role1;
  const auto bytes0 = readFile(generated / reference.artifacts.at("role0").file);
  const auto bytes1 = readFile(generated / reference.artifacts.at("role1").file);
  if (!role0.ParseFromArray(bytes0.data(), static_cast<int>(bytes0.size())) ||
      !role1.ParseFromArray(bytes1.data(), static_cast<int>(bytes1.size())))
    fail("cannot parse the generated role artifacts");
  renameTensor(role0, "role0.input_ids", SHARED_TOKEN);
  renameTensor(role1, "role1.input_ids", SHARED_TOKEN);
  renameTensor(role0, "role0.epoch_output.h", RENAMED_H);
  renameTensor(role0, "role0.epoch_output.pre_mix", RENAMED_PRE_MIX);
  // The two exports reuse private tensor names (torch auto names such as
  // `gather_6`); prefix role1's private tensors so the merged graph has one
  // producer per tensor.  Graph inputs, initializers and the two crossing
  // boundary tensors keep their shared names.
  {
    std::set<std::string> role0Names;
    for (const auto& node : role0.graph().node())
      for (const auto& output : node.output())
        if (!output.empty()) role0Names.insert(output);
    for (const auto& input : role0.graph().input()) role0Names.insert(input.name());
    for (const auto& initializer : role0.graph().initializer())
      role0Names.insert(initializer.name());
    // Only role1 tensors that would collide with a role0 tensor are renamed, so
    // state successor and diagnostic port names keep their exported identity.
    std::map<std::string, std::string> renames;
    for (const auto& node : role1.graph().node())
      for (const auto& output : node.output())
        if (!output.empty() && role0Names.count(output) != 0)
          renames.emplace(output, "r1/" + output);
    auto* graph1 = role1.mutable_graph();
    for (auto& node : *graph1->mutable_node()) {
      for (auto& input : *node.mutable_input()) {
        const auto found = renames.find(input);
        if (found != renames.end()) input = found->second;
      }
      for (auto& output : *node.mutable_output()) {
        const auto found = renames.find(output);
        if (found != renames.end()) output = found->second;
      }
    }
    for (auto& output : *graph1->mutable_output()) {
      const auto found = renames.find(output.name());
      if (found != renames.end()) output.set_name(found->second);
    }
  }

  // The role exports embed some shared tables under the same initializer name
  // with role-local values; rename the second copy before merging.
  {
    std::set<std::string> firstNames;
    for (const auto& initializer : role0.graph().initializer())
      firstNames.insert(initializer.name());
    std::map<std::string, std::string> renames;
    for (const auto& initializer : role1.graph().initializer())
      if (firstNames.count(initializer.name()) != 0)
        renames.emplace(initializer.name(), initializer.name() + "/role1");
    if (!renames.empty()) {
      auto* graph1 = role1.mutable_graph();
      for (auto& node : *graph1->mutable_node())
        for (auto& input : *node.mutable_input())
          if (const auto found = renames.find(input); found != renames.end())
            input = found->second;
      for (auto& initializer : *graph1->mutable_initializer())
        if (const auto found = renames.find(initializer.name()); found != renames.end())
          initializer.set_name(found->second);
    }
  }
  const auto ownership0 = roleOwnership(role0, 0, 4, 1);
  const auto ownership1 = roleOwnership(role1, 4, 8, 4);
  onnx::ModelProto merged;
  merged.set_ir_version(role0.ir_version());
  for (const auto& opset : role0.opset_import())
    *merged.add_opset_import() = opset;
  auto* graph = merged.mutable_graph();
  graph->set_name("spec272-deepseek-toy-merged-source");
  std::set<std::string> produced;
  std::map<std::string, std::string> initializerBytes;
  const auto appendNodes = [&] (const onnx::ModelProto& model) {
    for (const auto& node : model.graph().node()) {
      *graph->add_node() = node;
      for (const auto& output : node.output()) produced.insert(output);
    }
    for (const auto& initializer : model.graph().initializer()) {
      // The two role exports embed the shared Engram tables under the same
      // names; only an identical copy may be merged once.
      const auto found = initializerBytes.find(initializer.name());
      if (found != initializerBytes.end()) {
        if (found->second != initializer.SerializeAsString())
          fail("merged role artifacts disagree on initializer '" + initializer.name() + "'");
        continue;
      }
      initializerBytes.emplace(initializer.name(), initializer.SerializeAsString());
      *graph->add_initializer() = initializer;
    }
  };
  appendNodes(role0);
  const auto role0Nodes = static_cast<std::uint64_t>(role0.graph().node_size());
  appendNodes(role1);
  std::set<std::string> inputNames;
  for (const auto& input : role0.graph().input()) {
    *graph->add_input() = input;
    inputNames.insert(input.name());
  }
  for (const auto& input : role1.graph().input()) {
    if (inputNames.count(input.name()) != 0 || produced.count(input.name()) != 0) continue;
    *graph->add_input() = input;
    inputNames.insert(input.name());
  }
  std::set<std::string> outputNames;
  for (const auto& output : role0.graph().output()) {
    if (!outputNames.insert(output.name()).second) continue;
    *graph->add_output() = output;
  }
  for (const auto& output : role1.graph().output()) {
    if (!outputNames.insert(output.name()).second) continue;
    *graph->add_output() = output;
  }
  for (const auto& name : outputNames)
    if (produced.count(name) == 0)
      fail("merged graph output '" + name + "' has no producer");

  MergedToySource result;
  const auto wire = merged.SerializeAsString();
  result.bytes.assign(wire.begin(), wire.end());
  // Facts layers consume one semantic id per merged node, in layer order.
  std::vector<std::vector<std::uint64_t>> ordinalsByLayer(8);
  NativeJson mapping = NativeJson::object();
  const auto assign = [&] (const RoleOwnership& ownership, std::uint64_t offset,
                           std::uint64_t layerBase) {
    for (std::uint64_t layer = 0; layer < ownership.ordinalsByLayer.size(); ++layer) {
      const auto globalLayer = layerBase + layer;
      for (const auto port : ownership.ordinalsByLayer.at(layer))
        ordinalsByLayer.at(static_cast<std::size_t>(globalLayer)).push_back(offset + port);
    }
  };
  assign(ownership0, 0, 0);
  assign(ownership1, role0Nodes, 4);
  std::size_t assigned = 0;
  for (const auto& layer : ordinalsByLayer) assigned += layer.size();
  if (assigned != static_cast<std::size_t>(graph->node_size()))
    fail("explicit ownership does not cover every merged node");
  std::vector<std::vector<std::string>> nodes(8);
  for (std::size_t layer = 0; layer < nodes.size(); ++layer) {
    auto ordinals = ordinalsByLayer.at(layer);
    std::sort(ordinals.begin(), ordinals.end());
    for (std::size_t index = 0; index < ordinals.size(); ++index) {
      const auto ordinal = ordinals.at(index);
      // The maintained `layer-<n>` convention names one canonical node per
      // layer; the production role preparer derives the layer interval from it.
      const auto id = index == 0 ? "layer-" + std::to_string(layer)
                                 : "layer-" + std::to_string(layer) + "/onnx/" +
                                     std::to_string(ordinal);
      mapping[id] = std::vector<std::uint64_t>{ordinal};
      nodes.at(layer).push_back(id);
    }
  }
  result.nodeMapping = std::move(mapping);
  result.facts = factsWithNodes(reference, nodes);
  return result;
}

// ------------------------------------------------------------ catalog fixture

NativeAssemblyControl
assemblyControl()
{
  return {std::chrono::steady_clock::now() + std::chrono::minutes(5), [] {}, 64U << 20,
          64U << 20};
}

NativeJson
resourceProfileJson()
{
  return NativeJson{{"backends", std::vector<std::string>{"onnxruntime"}},
                    {"weight_bytes", 512U << 20},
                    {"workspace_bytes", 512U << 20},
                    {"kv_bytes", 0},
                    {"activation_bytes", 512U << 20},
                    {"transient_bytes", 0},
                    {"safety_margin", 1.1}};
}

NativeJson
stateMappingJson(const Reference& reference)
{
  const auto facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(mergedFactsJson(reference)));
  NativeJson inputs = NativeJson::object();
  NativeJson outputs = NativeJson::object();
  const std::array<std::pair<std::string, std::string>, 2> roles{{
    {"role0", ROLE0}, {"role1", ROLE1}}};
  for (const auto& [artifact, roleName] : roles) {
    const auto& artifactRef = reference.artifacts.at(artifact);
    std::map<std::string, const StateRef*> byInput;
    for (const auto& state : artifactRef.states) byInput.emplace(state.input, &state);
    NativeJson roleInputs = NativeJson::object();
    NativeJson roleOutputs = NativeJson::object();
    for (std::uint64_t layer = 0; layer < facts.layerCount; ++layer) {
      const auto begin = artifact == "role0" ? 0 : 4;
      const auto end = artifact == "role0" ? 4 : 8;
      if (layer < begin || layer >= end) continue;
      for (const auto& slot : facts.layerAt(layer).stateSlots) {
        std::string physical;
        if (slotSuffix(slot.name) == "engram_tail") physical = artifact + ".engram_tail";
        else physical = artifact + "." + slot.name;
        const auto found = byInput.find(physical);
        if (found == byInput.end())
          fail("artifact " + artifact + " has no state input " + physical);
        roleInputs[slot.name] = std::vector<std::string>{found->second->input};
        roleOutputs[slot.name] = std::vector<std::string>{found->second->output};
      }
    }
    inputs[roleName] = std::move(roleInputs);
    outputs[roleName] = std::move(roleOutputs);
  }
  return NativeJson{{"inputs", std::move(inputs)}, {"outputs", std::move(outputs)}};
}

struct MergedCatalog
{
  NativeJson json;
  NativeModelDescriptor descriptor;
  NativeCanonicalSource source;
};

MergedCatalog
makeMergedCatalog(const Reference& reference, const MergedToySource& merged,
                  const NativeAssemblyControl& control)
{
  MergedCatalog result;
  result.source.modelBytes = merged.bytes;
  const auto identity = canonicalOnnxSourceIdentity(result.source, control);
  result.descriptor = fixture::completeModel(
    {MODEL_NAME, digestOf("content|" + std::string(MODEL_NAME)),
     digestOf("semantics|" + std::string(MODEL_NAME)), identity.graphDigest, "onnx", "fp32",
     "deepseek-v41", "1"});
  result.descriptor.sourceRevision = MODEL_REVISION;
  const auto facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(merged.facts));
  const auto mapping = stateMappingJson(reference);
  result.json = NativeJson{
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(result.descriptor.canonicalJson())},
    {"source", {{"data_name", "/fixture/spec272/merged-source"},
                {"digest", nativePlanningDigest(merged.bytes.data(), merged.bytes.size())},
                {"model_manifest_digest", digestOf("toy-manifest")},
                {"canonical_graph_digest", identity.graphDigest}}},
    {"recipe", {{"artifact_profile_digest", digestOf("toy-profile")},
                {"assembler_descriptor_digest", digestOf("toy-assembler")},
                {"backend_abi", "fixture-abi"},
                {"precision", "fp32"},
                {"quantization", "none"},
                {"layout", "NCHW"},
                {"padding", "none"},
                {"protection_epoch", "fixture-epoch"},
                {"max_source_bytes", 8U << 20},
                {"max_assembled_bytes", 8U << 20},
                {"max_nodes", merged.nodeMapping.size()}}},
    {"publication", {{"artifact_root", "/fixture/artifacts"}}},
    {"input_format", "JSON"},
    {"max_payload_bytes", 256},
    {"splitter", {{"kind", "DEEPSEEK_V41"},
                  {"roles", std::vector<std::string>{ROLE0, ROLE1}},
                  {"input_ingress_role", ROLE0},
                  {"result_egress_role", ROLE1},
                  {"layer_cut", 4},
                  {"boundary_outputs",
                   std::vector<std::string>{RENAMED_H, RENAMED_PRE_MIX}},
                  {"facts_digest", facts.digest()},
                  {"artifact_digests_by_role",
                   NativeJson{{ROLE0, std::vector<std::string>{digestOf("artifact-role0")}},
                              {ROLE1, std::vector<std::string>{digestOf("artifact-role1")}}}},
                  {"fragment_digests_by_role",
                   NativeJson{{ROLE0, digestOf("fragment-role0")},
                              {ROLE1, digestOf("fragment-role1")}}},
                  {"resources_by_role",
                   NativeJson{{ROLE0, resourceProfileJson()},
                              {ROLE1, resourceProfileJson()}}}}},
    {"deepseek_v41", merged.facts},
    {"node_mapping", merged.nodeMapping},
    {"state_inputs", mapping.at("inputs")},
    {"state_outputs", mapping.at("outputs")}};
  return result;
}

NativeRequestCatalog
loadMergedCatalog(const MergedCatalog& catalog, const NativeAssemblyControl& control)
{
  auto source = catalog.source;
  return NativeRequestCatalog::load(nativeCanonicalJson(catalog.json), std::move(source),
                                    control);
}


// ------------------------------------------------------------ FULL layout

/** One frozen whole-model source plus its explicit per-layer node ownership. */
struct FullToySource
{
  std::vector<std::uint8_t> bytes;
  NativeJson nodeMapping = NativeJson::object();
  std::vector<std::vector<std::string>> nodes;
  NativeJson facts;
};

std::vector<std::uint8_t>
readGeneratedArtifact(const Reference& reference, const std::string& artifact)
{
  return readFile(reference.generatedRoot / reference.artifacts.at(artifact).file);
}

/** Facts of the real whole-model export.
 *
 * `full.onnx` shares one Engram tail between layers 1 and 4.  Only the highest
 * Engram layer owns that physical successor, so the FULL layout declares it as
 * that layer's state.  The two-role pipeline layout keeps the role-local tails
 * of the exported role artifacts (`toyFactsJson(..., true)`): both layouts are
 * expressed from the same frozen source model without copying weights or
 * changing any arithmetic.
 */
FullToySource
buildFullToySource(const Reference& reference)
{
  FullToySource result;
  result.bytes = readGeneratedArtifact(reference, "full");
  onnx::ModelProto model;
  if (!model.ParseFromArray(result.bytes.data(),
                            static_cast<int>(result.bytes.size())))
    fail("cannot parse the generated full artifact");
  // The maintained exporter appends every state successor `Identity` at the
  // graph tail, so ordinal order alone cannot express layer ownership; the
  // tensor names encode the ownership the catalog consumes explicitly.
  const auto ownership = roleOwnership(model, 0, 8, 4);
  result.nodes.resize(ownership.ordinalsByLayer.size());
  for (std::size_t layer = 0; layer < ownership.ordinalsByLayer.size(); ++layer) {
    auto ordinals = ownership.ordinalsByLayer.at(layer);
    if (ordinals.empty()) fail("full graph layer has no owned node");
    std::sort(ordinals.begin(), ordinals.end());
    for (std::size_t index = 0; index < ordinals.size(); ++index) {
      const auto id = index == 0 ? "layer-" + std::to_string(layer)
                                 : "layer-" + std::to_string(layer) + "/onnx/" +
                                     std::to_string(ordinals.at(index));
      result.nodeMapping[id] = std::vector<std::uint64_t>{ordinals.at(index)};
      result.nodes.at(layer).push_back(id);
    }
  }
  result.facts = toyFactsJson(reference, false);
  auto layers = result.facts.at("layers");
  for (std::size_t layer = 0; layer < result.nodes.size(); ++layer) {
    // The whole-model export shares ONE position counter: only layer 0's input
    // is consumed, the remaining declared cursor inputs are dead.  A reusable
    // state slot must name a tensor the role actually binds, so the facts list
    // the single live cursor instead of the seven unused declarations.
    NativeJson slots = NativeJson::array();
    for (const auto& slot : layers.at(layer).at("stateSlots")) {
      if (slotSuffix(slot.at("name").get<std::string>()) == "window_cursor" && layer != 0)
        continue;
      slots.push_back(slot);
    }
    layers.at(layer)["stateSlots"] = std::move(slots);
    layers.at(layer)["nodes"] = result.nodes.at(layer);
  }
  result.facts["layers"] = std::move(layers);
  return result;
}

/** Physical whole-model state tensor of one semantic facts slot. */
std::string
fullPhysicalStateName(const std::string& semanticSlot)
{
  return slotSuffix(semanticSlot) == "engram_tail"
    ? std::string("full.engram_tail")
    : "full." + semanticSlot;
}

/** Whole-model state map: one FULL role owning every facts slot. */
NativeJson
fullStateMappingJson(const Reference& reference, const NativeJson& factsJson)
{
  const auto facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(factsJson));
  NativeJson roleInputs = NativeJson::object();
  NativeJson roleOutputs = NativeJson::object();
  for (std::uint64_t layer = 0; layer < facts.layerCount; ++layer) {
    for (const auto& slot : facts.layerAt(layer).stateSlots) {
      const auto physical = fullPhysicalStateName(slot.name);
      const auto state = reference.artifacts.at("full").stateByInput(physical);
      roleInputs[slot.name] = std::vector<std::string>{state.input};
      roleOutputs[slot.name] = std::vector<std::string>{state.output};
    }
  }
  return NativeJson{
    {"inputs", NativeJson{{FULL_ROLE, std::move(roleInputs)}}},
    {"outputs", NativeJson{{FULL_ROLE, std::move(roleOutputs)}}}};
}

/** One production catalog over the real whole-model export. */
struct FullCatalog
{
  NativeJson json;
  NativeModelDescriptor descriptor;
  NativeCanonicalSource source;
};

FullCatalog
makeFullCatalog(const Reference& reference, const NativeAssemblyControl& control)
{
  const auto source = buildFullToySource(reference);
  FullCatalog result;
  result.source.modelBytes = source.bytes;
  const auto identity = canonicalOnnxSourceIdentity(result.source, control);
  result.descriptor = fixture::completeModel(
    {MODEL_NAME, digestOf("content|" + std::string(MODEL_NAME)),
     digestOf("semantics|" + std::string(MODEL_NAME)), identity.graphDigest, "onnx", "fp32",
     "deepseek-v41", "1"});
  result.descriptor.sourceRevision = MODEL_REVISION;
  const auto facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(source.facts));
  const auto mapping = fullStateMappingJson(reference, source.facts);
  result.json = NativeJson{
    {"schema", "ndnsf-di-native-request-catalog-v1"},
    {"model", nativeParseJson(result.descriptor.canonicalJson())},
    {"source", {{"data_name", "/fixture/spec272/full-source"},
                {"digest", nativePlanningDigest(source.bytes.data(), source.bytes.size())},
                {"model_manifest_digest", digestOf("toy-manifest")},
                {"canonical_graph_digest", identity.graphDigest}}},
    {"recipe", {{"artifact_profile_digest", digestOf("toy-profile")},
                {"assembler_descriptor_digest", digestOf("toy-assembler")},
                {"backend_abi", "fixture-abi"},
                {"precision", "fp32"},
                {"quantization", "none"},
                {"layout", "NCHW"},
                {"padding", "none"},
                {"protection_epoch", "fixture-epoch"},
                {"max_source_bytes", 16U << 20},
                {"max_assembled_bytes", 16U << 20},
                {"max_nodes", source.nodeMapping.size()}}},
    {"publication", {{"artifact_root", "/fixture/artifacts"}}},
    {"input_format", "JSON"},
    {"max_payload_bytes", 256},
    {"splitter", {{"kind", "DEEPSEEK_V41"},
                  {"roles", std::vector<std::string>{FULL_ROLE}},
                  {"input_ingress_role", FULL_ROLE},
                  {"result_egress_role", FULL_ROLE},
                  {"boundary_outputs", std::vector<std::string>{}},
                  {"facts_digest", facts.digest()},
                  {"artifact_digests_by_role",
                   NativeJson{{FULL_ROLE, std::vector<std::string>{digestOf("artifact-full")}}}},
                  {"fragment_digests_by_role",
                   NativeJson{{FULL_ROLE, digestOf("fragment-full")}}},
                  {"resources_by_role",
                   NativeJson{{FULL_ROLE, resourceProfileJson()}}}}},
    {"deepseek_v41", source.facts},
    {"node_mapping", source.nodeMapping},
    {"state_inputs", mapping.at("inputs")},
    {"state_outputs", mapping.at("outputs")}};
  return result;
}

NativeRequestCatalog
loadCatalogJson(const NativeJson& json, NativeCanonicalSource source,
                const NativeAssemblyControl& control)
{
  return NativeRequestCatalog::load(nativeCanonicalJson(json), std::move(source), control);
}

const Reference&
toyReference();

/** One loaded catalog with the exact inputs it was sealed from.
 *
 * Inspecting and preparing the whole-model export is expensive, and every case
 * below must observe the same sealed receipts.  The static bundles make the
 * suite load each layout once instead of once per case. */
struct LoadedCatalogBundle
{
  NativeJson json;
  NativeCanonicalSource source;
  NativeRequestCatalog catalog;
};

const LoadedCatalogBundle&
loadedFullCatalogBundle()
{
  static const LoadedCatalogBundle bundle = [] {
    const auto& reference = toyReference();
    const auto control = assemblyControl();
    const auto full = makeFullCatalog(reference, control);
    LoadedCatalogBundle value;
    value.json = full.json;
    value.source = full.source;
    value.catalog = loadCatalogJson(full.json, full.source, control);
    return value;
  }();
  return bundle;
}

const LoadedCatalogBundle&
loadedPipelineCatalogBundle()
{
  static const LoadedCatalogBundle bundle = [] {
    const auto& reference = toyReference();
    const auto control = assemblyControl();
    const auto merged = mergeToyArtifacts(reference, reference.generatedRoot);
    const auto pipeline = makeMergedCatalog(reference, merged, control);
    LoadedCatalogBundle value;
    value.json = pipeline.json;
    value.source = pipeline.source;
    value.catalog = loadCatalogJson(pipeline.json, pipeline.source, control);
    return value;
  }();
  return bundle;
}

// ------------------------------------------------------------ tests

const Reference&
toyReference()
{
  static const Reference reference = Reference::load(toyFixtureRoot());
  return reference;
}

BOOST_AUTO_TEST_SUITE(Spec272DeepSeekExecution)

/** Audit 1: the real generated role artifacts load through the production
 * DEEPSEEK_V41 catalog route.
 *
 * The maintained exporter appends every state successor Identity node at the
 * graph tail, so the catalog's node ownership must come from the explicit
 * mapping instead of ordinal order.  This case builds that explicit mapping from
 * the actual exported graphs and proves the catalog accepts it, seals the V2
 * plan, and rejects an ownership that moves a successor node to another role.
 */
BOOST_AUTO_TEST_CASE(LoadsTheRealExportedRolesThroughTheDeepSeekCatalogRoute)
{
  const auto& reference = toyReference();
  const auto control = assemblyControl();
  const auto merged = mergeToyArtifacts(reference, reference.generatedRoot);
  const auto catalog = makeMergedCatalog(reference, merged, control);
  const auto loaded = loadMergedCatalog(catalog, control);
  BOOST_REQUIRE(loaded.planningCache);
  BOOST_REQUIRE_EQUAL(loaded.planningCache->candidates.size(), 1U);
  const auto& prepared = loaded.planningCache->candidates.front();
  const auto& plan = prepared.candidate.executionPlan;

  // The catalog plan is the V2 per-role whole-region template.
  BOOST_CHECK_EQUAL(plan.stepPlanVersion, NATIVE_STEP_PLAN_VERSION_V2);
  BOOST_REQUIRE_EQUAL(plan.steps.size(), 2U);
  BOOST_REQUIRE_EQUAL(plan.roles.size(), 2U);
  BOOST_CHECK_EQUAL(plan.steps.at(0).stepId, std::string(ROLE0) + "/call/0");
  BOOST_CHECK_EQUAL(plan.steps.at(1).stepId, std::string(ROLE1) + "/call/0");
  BOOST_CHECK(plan.steps.at(0).onnxNodeIndices.empty());
  BOOST_CHECK(plan.steps.at(1).onnxNodeIndices.empty());
  const auto mergedFacts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(merged.facts));
  const auto factSlots = [&mergedFacts] (std::uint64_t layerBegin,
                                         std::uint64_t layerEnd) {
    std::size_t count = 0;
    for (std::uint64_t layer = layerBegin; layer < layerEnd; ++layer)
      count += mergedFacts.layerAt(layer).stateSlots.size();
    return count;
  };
  BOOST_CHECK_EQUAL(plan.steps.at(0).localStateSlots.size(), factSlots(0, 4));
  BOOST_CHECK_EQUAL(plan.steps.at(1).localStateSlots.size(), factSlots(4, 8));
  BOOST_TEST_MESSAGE("spec272 catalog plan: version=" << plan.stepPlanVersion
                     << " roles=" << plan.roles.size() << " steps=" << plan.steps.size()
                     << " localStateSlots=" << factSlots(0, 4) << "/" << factSlots(4, 8)
                     << " statePairs=" << (factSlots(0, 4) + factSlots(4, 8))
                     << " handoff=" << RENAMED_H << "," << RENAMED_PRE_MIX);
  for (const auto& name : {SHARED_TOKEN}) {
    for (const auto& step : plan.steps) {
      const auto slot = std::find_if(step.inputSlots.begin(), step.inputSlots.end(),
        [&name] (const auto& value) { return value.slotId == name; });
      BOOST_REQUIRE(slot != step.inputSlots.end());
      BOOST_CHECK_EQUAL(slot->source, "EPOCH_INPUT");
    }
  }
  // The renamed stage handoff is the sealed REMOTE_STEP boundary.
  for (const auto& name : {RENAMED_H, RENAMED_PRE_MIX}) {
    const auto slot = std::find_if(plan.steps.at(1).inputSlots.begin(),
      plan.steps.at(1).inputSlots.end(),
      [&name] (const auto& value) { return value.slotId == name; });
    BOOST_REQUIRE(slot != plan.steps.at(1).inputSlots.end());
    BOOST_CHECK_EQUAL(slot->source, "REMOTE_STEP");
    BOOST_CHECK_EQUAL(slot->producerStepId, plan.steps.at(0).stepId);
    BOOST_CHECK_EQUAL(slot->producerSlotId, name);
  }
  BOOST_CHECK_EQUAL(plan.dependencies.size(), 2U);
  BOOST_REQUIRE_EQUAL(prepared.roles.size(), 2U);
  const auto states = deepseek::buildDeepSeekV41StateContract(
    mergedFacts, prepared.candidate, prepared.roles);
  BOOST_CHECK_EQUAL(states.stateInputNames.size(), factSlots(0, 4) + factSlots(4, 8));
  BOOST_CHECK(std::find(states.stateInputNames.begin(), states.stateInputNames.end(),
                        "role0.layer0.window_cursor") != states.stateInputNames.end());
  BOOST_CHECK(std::find(states.stateInputNames.begin(), states.stateInputNames.end(),
                        "role1.layer4.compress_len") != states.stateInputNames.end());

  // Negative: moving one role-0 successor Identity node to a layer owned by role
  // 1 makes the successor tensor foreign to its own role and must be rejected.
  auto broken = catalog;
  auto factsJson = broken.json.at("deepseek_v41");
  auto layers = factsJson.at("layers");
  auto role0Layer0Nodes = layers.at(0).at("nodes");
  auto brokenId = role0Layer0Nodes.front().get<std::string>();
  role0Layer0Nodes.erase(role0Layer0Nodes.begin());
  layers.at(0)["nodes"] = role0Layer0Nodes;
  auto role1Layer7Nodes = layers.at(7).at("nodes");
  role1Layer7Nodes.push_back(brokenId);
  layers.at(7)["nodes"] = role1Layer7Nodes;
  factsJson["layers"] = layers;
  const auto refreshed = DeepSeekV41Facts::fromJson(nativeCanonicalJson(factsJson));
  broken.json["deepseek_v41"] = factsJson;
  broken.json["splitter"]["facts_digest"] = refreshed.digest();
  std::string firstFailure;
  try {
    (void)loadMergedCatalog(broken, control);
    firstFailure = "no rejection";
  }
  catch (const std::exception& error) {
    firstFailure = error.what();
  }
  BOOST_TEST_MESSAGE("spec272 catalog ownership negative: " << firstFailure);
  BOOST_CHECK_MESSAGE(firstFailure.find("produced by role") != std::string::npos ||
                      firstFailure.find("belongs to a foreign role") != std::string::npos ||
                      firstFailure.find("node ownership") != std::string::npos,
                      "moved successor ownership must be rejected: " << firstFailure);
}

/** Exported (production) catalog of one layout over the one canonical source.
 *
 * The exporter writes exactly these files; the case loads them the same way the
 * deployment does (catalog JSON + inline-initializer source bytes) so it proves
 * the committed T03 inputs, not a test-side reconstruction. */
struct ExportedCatalog
{
  NativeJson json;
  NativeCanonicalSource source;
  NativeRequestCatalog catalog;
};

ExportedCatalog
loadExportedCatalog(const std::filesystem::path& directory, const std::string& layout,
                    const NativeAssemblyControl& control)
{
  const auto catalogPath = directory / ("catalog-" + layout + ".json");
  if (!std::filesystem::exists(catalogPath))
    fail("missing exported catalog " + catalogPath.string() +
         " (run export_catalog.py)");
  ExportedCatalog result;
  const auto text = readFile(catalogPath);
  result.json = nativeParseJson(std::string(text.begin(), text.end()));
  result.source.modelBytes = readFile(directory / "deepseek_v41_toy_source_t03.onnx");
  result.catalog = NativeRequestCatalog::load(nativeCanonicalJson(result.json),
                                              result.source, control);
  return result;
}

const ExportedCatalog&
loadedExportedFullCatalog()
{
  static const ExportedCatalog catalog = [] {
    return loadExportedCatalog(toyReference().generatedRoot, "full", assemblyControl());
  }();
  return catalog;
}

const ExportedCatalog&
loadedExportedPipelineCatalog()
{
  static const ExportedCatalog catalog = [] {
    return loadExportedCatalog(toyReference().generatedRoot, "pp", assemblyControl());
  }();
  return catalog;
}

const ExportedCatalog&
loadedCrossGroupCatalog()
{
  static const auto catalog = loadExportedCatalog(toyReference().generatedRoot / "cross-group",
                                                   "pp", assemblyControl());
  return catalog;
}

BOOST_AUTO_TEST_CASE(SealsCrossGroupLiveGraphPortsBeforePlanning)
{
  const auto control = assemblyControl();
  const auto& exported = loadedCrossGroupCatalog();
  BOOST_REQUIRE(exported.catalog.planningCache);
  BOOST_REQUIRE_EQUAL(exported.catalog.planningCache->candidates.size(), 1U);
  const auto& prepared = exported.catalog.planningCache->candidates.front();
  const auto& plan = prepared.candidate.executionPlan;
  BOOST_REQUIRE_EQUAL(plan.steps.size(), 2U);
  BOOST_CHECK_EQUAL(prepared.roles.at(0).layerEnd, 2U);
  BOOST_CHECK_EQUAL(prepared.roles.at(1).layerBegin, 2U);
  BOOST_CHECK_EQUAL(prepared.roles.at(1).layerEnd, 8U);

  const std::vector<std::string> frontier{
    "role1.epoch_input.L1.compress_idx", "role1.epoch_input.L1.compress_kv",
    "role1.epoch_input.L1.compress_len", "role1.epoch_input.L1.h",
    "role1.epoch_input.L1.index_k", "role1.epoch_input.L1.pre_mix",
    "role1.epoch_input.engram_tail", "role1.epoch_input.window_cursor"};
  BOOST_CHECK(prepared.candidate.crossPartitionTensors == frontier);
  BOOST_CHECK_EQUAL(plan.dependencies.size(), frontier.size());
  for (const auto& name : frontier) {
    const auto& inputs = plan.steps.at(1).inputSlots;
    const auto slot = std::find_if(inputs.begin(), inputs.end(), [&name] (const auto& input) {
      return input.slotId == name;
    });
    BOOST_REQUIRE_MESSAGE(slot != inputs.end(), "missing consumer port " << name);
    BOOST_CHECK_EQUAL(slot->source, "REMOTE_STEP");
    BOOST_CHECK_EQUAL(slot->producerStepId, plan.steps.front().stepId);
    BOOST_CHECK_EQUAL(slot->producerSlotId, name);
    if (name == frontier.front()) {
      BOOST_CHECK_EQUAL(slot->dtype, "int64");
      BOOST_REQUIRE_EQUAL(slot->shape.size(), 3U);
      BOOST_CHECK_EQUAL(std::get<std::string>(slot->shape.at(1)), "seq");
    }
  }

  for (const auto& [wrongSize, reason] : std::vector<std::pair<bool, std::string>>{
         {false, "has no matching graph producer"}, {true, "graph type differs from facts"}}) {
    auto broken = exported.json;
    auto& facts = broken.at("deepseek_v41");
    auto& topK = facts.at("carriedState").at(2);
    if (wrongSize)
      topK.at("shape").at(2) = 4;
    else
      topK.at("liveTensor") = "role1.epoch_input.L1.unproduced";
    broken.at("splitter")["facts_digest"] = DeepSeekV41Facts::fromJson(
      nativeCanonicalJson(facts)).digest();
    BOOST_CHECK_EXCEPTION(loadCatalogJson(broken, exported.source, control), std::exception,
                          [&reason] (const auto& error) {
                            return std::string(error.what()).find(reason) != std::string::npos;
                          });
  }
}

BOOST_AUTO_TEST_CASE(RejectsStaleOrCancelledCrossGroupTopKBeforeTheCall)
{
  class HandoffIo final : public DependencyIo
  {
  public:
    std::future<TensorBundle>
    prefetchInput(const std::string&, const DependencyEdge& edge) override
    {
      if (edge.consumerSlotId == "role1.epoch_input.L1.compress_idx") ++topKReads;
      std::promise<TensorBundle> output;
      output.set_value(inputs.at(edge.scope));
      return output.get_future();
    }

    void
    publishOutput(const std::string&, const DependencyEdge&, const TensorBundle&) override
    {
      ++publications;
    }

    std::map<std::string, TensorBundle> inputs;
    std::atomic<int> topKReads{0};
    std::atomic<int> publications{0};
  };

  const auto& plan = loadedCrossGroupCatalog().catalog.planningCache->candidates.front()
                       .candidate.executionPlan;
  NativeProviderAssignment placement;
  placement.providerByRole = {{ROLE0, "/fixture/provider-0"}, {ROLE1, "/fixture/provider-1"}};
  auto role = roleSpecFor(plan, ROLE1, REQUEST_ID, placement, "/fixture/provider-1", 2);
  role.requestId = REQUEST_ID;
  role.attemptEpoch = 1;
  role.inferenceEpoch = 2;
  GenerationEpochLineageV1 lineage;
  lineage.requestId = REQUEST_ID;
  lineage.attemptEpoch = 1;
  lineage.planDigest = digestOf("cross-group-plan");
  lineage.generationId = "cross-group-decode";
  lineage.streamEpoch = 2;
  lineage.inferenceEpoch = 2;
  lineage.transitionKind = GenerationEpochLineageV1::DECODE;
  lineage.logicalPrefixDigest = digestOf("cross-group-prefix");
  lineage.logicalPrefixTokenCount = 8;
  lineage.positionDigest = digestOf("cross-group-position");
  role.generationLineage = lineage;

  for (const bool cancel : {false, true}) {
    auto io = std::make_shared<HandoffIo>();
    for (const auto& edge : role.inputs) {
      const auto& slots = role.steps->front().inputSlots;
      const auto slot = std::find_if(slots.begin(), slots.end(), [&edge] (const auto& input) {
        return input.slotId == edge.consumerSlotId;
      });
      BOOST_REQUIRE(slot != slots.end());
      NamedTensor tensor;
      tensor.name = slot->slotId;
      tensor.elementType = slot->dtype == "int64" ? TensorElementType::Int64
                                                : TensorElementType::Float32;
      std::size_t elements = 1;
      for (const auto& dim : slot->shape) {
        const auto* fixed = std::get_if<std::int64_t>(&dim);
        tensor.shape.push_back(fixed ? *fixed : 1);
        elements *= tensor.shape.back();
      }
      tensor.payload.resize(elements * (tensor.elementType == TensorElementType::Int64 ? 8 : 4));
      auto expected = lineage;
      expected.producerRole = edge.producerRole;
      expected.consumerRole = edge.consumerRole;
      expected.operationIndex = edge.collectiveOperationIndex;
      if (!cancel && tensor.name == "role1.epoch_input.L1.compress_idx")
        --expected.inferenceEpoch;
      io->inputs.emplace(edge.scope, attachGenerationEpochLineage(
        makeEncodedTensorBundle(edge.scope, {std::move(tensor)}), expected));
    }
    ProviderRoleWorker worker(1);
    std::atomic<int> calls{0};
    auto runner = makeNativeModelRunner([&calls] (const RoleExecutionContext&) {
      ++calls;
      return std::map<std::string, TensorBundle>{};
    });
    auto result = worker.executeAsync(REQUEST_ID, role, io, std::move(runner), {}, {}, [&] {
      if (cancel && io->topKReads.load() != 0) throw std::runtime_error("ATTEMPT_CANCELLED");
    });
    BOOST_CHECK_EXCEPTION(result.get(), std::runtime_error, [cancel] (const auto& error) {
      return std::string(error.what()) ==
             (cancel ? "ATTEMPT_CANCELLED" : "GENERATION_EPOCH_LINEAGE_MISMATCH");
    });
    BOOST_CHECK_EQUAL(io->topKReads.load(), 1);
    BOOST_CHECK_EQUAL(io->publications.load(), 0);
    BOOST_CHECK_EQUAL(calls.load(), 0);
  }
}

/** C3: one original graph and initializer set seal both layouts.
 *
 * The exported FULL and PP catalogs are loaded through the production
 * `NativeRequestCatalog::load` route from the committed source bytes.  Both pin
 * the same source file/canonical graph/canonical initializer/sealed model
 * manifest identity and the same model facts; each seals its own layout/role
 * prepared receipts and its own candidate, so a layout cannot silently bind a
 * second export.
 */
BOOST_AUTO_TEST_CASE(SealsFullAndPipelineLayoutsFromTheSameFrozenExports)
{
  const auto& fullCatalog = loadedExportedFullCatalog();
  const auto& pipelineCatalog = loadedExportedPipelineCatalog();
  BOOST_REQUIRE(fullCatalog.catalog.planningCache);
  BOOST_REQUIRE(pipelineCatalog.catalog.planningCache);
  BOOST_REQUIRE_EQUAL(fullCatalog.catalog.planningCache->candidates.size(), 1U);
  BOOST_REQUIRE_EQUAL(pipelineCatalog.catalog.planningCache->candidates.size(), 1U);
  const auto& fullPrepared = fullCatalog.catalog.planningCache->candidates.front();
  const auto& pipelinePrepared = pipelineCatalog.catalog.planningCache->candidates.front();
  const auto& fullPlan = fullPrepared.candidate.executionPlan;
  const auto& pipelinePlan = pipelinePrepared.candidate.executionPlan;

  // One source: the committed catalogs both read the same canonical bytes.
  BOOST_CHECK(fullCatalog.source.modelBytes == pipelineCatalog.source.modelBytes);
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.canonicalSourceDigest,
                    pipelineCatalog.catalog.model.canonicalSourceDigest);
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.canonicalGraphDigest,
                    pipelineCatalog.catalog.model.canonicalGraphDigest);
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.canonicalInitializerDigest,
                    pipelineCatalog.catalog.model.canonicalInitializerDigest);
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.modelManifestDigest,
                    pipelineCatalog.catalog.model.modelManifestDigest);
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.descriptor.graphDigest,
                    pipelineCatalog.catalog.model.descriptor.graphDigest);
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.descriptor.modelName,
                    pipelineCatalog.catalog.model.descriptor.modelName);
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.descriptor.sourceRevision,
                    pipelineCatalog.catalog.model.descriptor.sourceRevision);
  BOOST_CHECK_EQUAL(nativeCanonicalJson(fullCatalog.json.at("deepseek_v41")),
                    nativeCanonicalJson(pipelineCatalog.json.at("deepseek_v41")));
  const auto facts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(fullCatalog.json.at("deepseek_v41")));
  std::size_t factSlots = 0;
  for (std::uint64_t layer = 0; layer < facts.layerCount; ++layer)
    factSlots += facts.layerAt(layer).stateSlots.size();
  BOOST_CHECK_EQUAL(factSlots, 19U);

  // FULL form: one role over every layer, no cut and no cross-role state.
  BOOST_REQUIRE_EQUAL(fullPlan.roles.size(), 1U);
  BOOST_CHECK_EQUAL(fullPlan.roles.front(), std::string(FULL_ROLE));
  BOOST_REQUIRE_EQUAL(fullPrepared.roles.size(), 1U);
  BOOST_CHECK_EQUAL(fullPrepared.roles.front().selectedRole, std::string(FULL_ROLE));
  BOOST_CHECK_EQUAL(fullPrepared.roles.front().layerBegin, 0U);
  BOOST_CHECK_EQUAL(fullPrepared.roles.front().layerEnd, 8U);
  BOOST_CHECK(fullPrepared.candidate.crossPartitionTensors.empty());
  BOOST_CHECK(fullPlan.dependencies.empty());
  BOOST_REQUIRE_EQUAL(fullPlan.steps.size(), 1U);
  BOOST_CHECK_EQUAL(fullPlan.steps.front().stepId, std::string(FULL_ROLE) + "/call/0");
  BOOST_CHECK_EQUAL(fullPlan.steps.front().operation, "CALL_SUBGRAPH");
  BOOST_CHECK_EQUAL(fullPlan.steps.front().localStateSlots.size(), factSlots);
  const auto fullStates = deepseek::buildDeepSeekV41StateContract(
    facts, fullPrepared.candidate, fullPrepared.roles);
  BOOST_CHECK_EQUAL(fullStates.stateInputNames.size(), factSlots);
  BOOST_CHECK(std::find(fullStates.stateInputNames.begin(),
                        fullStates.stateInputNames.end(),
                        "role0.engram_tail") != fullStates.stateInputNames.end());
  BOOST_CHECK(std::find(fullStates.stateInputNames.begin(),
                        fullStates.stateInputNames.end(),
                        "role1.engram_tail") == fullStates.stateInputNames.end());
  BOOST_CHECK(std::find(fullStates.stateInputNames.begin(),
                        fullStates.stateInputNames.end(),
                        "role1.layer4.window_kv") != fullStates.stateInputNames.end());

  // Pipeline form: two roles over the same graph, one legal cut, and exactly
  // the graph's crossing tensors as the sealed handoff (including the explicit
  // shared-Engram-tail epoch tensor).
  BOOST_REQUIRE_EQUAL(pipelinePlan.roles.size(), 2U);
  BOOST_REQUIRE_EQUAL(pipelinePrepared.roles.size(), 2U);
  BOOST_REQUIRE_EQUAL(pipelinePlan.steps.size(), 2U);
  BOOST_CHECK_EQUAL(pipelinePrepared.roles.at(0).layerBegin, 0U);
  BOOST_CHECK_EQUAL(pipelinePrepared.roles.at(0).layerEnd, 4U);
  BOOST_CHECK_EQUAL(pipelinePrepared.roles.at(1).layerBegin, 4U);
  BOOST_CHECK_EQUAL(pipelinePrepared.roles.at(1).layerEnd, 8U);
  BOOST_CHECK_EQUAL(pipelinePrepared.candidate.crossPartitionTensors.size(), 3U);
  std::vector<std::string> expectedBoundary{
    "role1.engram_tail.epoch", "role1.epoch_input.h", "role1.epoch_input.pre_mix"};
  auto boundary = pipelinePrepared.candidate.crossPartitionTensors;
  std::sort(boundary.begin(), boundary.end());
  BOOST_CHECK(boundary == expectedBoundary);
  // Each crossing tensor is a REMOTE_STEP input of the egress role and an
  // output of the ingress step.
  for (const auto& name : expectedBoundary) {
    const auto input = std::find_if(pipelinePlan.steps.at(1).inputSlots.begin(),
      pipelinePlan.steps.at(1).inputSlots.end(),
      [&name] (const auto& slot) { return slot.slotId == name; });
    BOOST_REQUIRE_MESSAGE(input != pipelinePlan.steps.at(1).inputSlots.end(),
                          "missing REMOTE_STEP input " << name);
    BOOST_CHECK_EQUAL(input->source, "REMOTE_STEP");
    BOOST_CHECK_EQUAL(input->producerStepId, pipelinePlan.steps.at(0).stepId);
  }
  const auto pipelineStates = deepseek::buildDeepSeekV41StateContract(
    facts, pipelinePrepared.candidate, pipelinePrepared.roles);
  BOOST_CHECK_EQUAL(pipelineStates.stateInputNames.size(), factSlots);
  BOOST_CHECK(std::find(pipelineStates.stateInputNames.begin(),
                        pipelineStates.stateInputNames.end(),
                        "role0.engram_tail") != pipelineStates.stateInputNames.end());

  // The canonical node mapping covers every source node in both catalogs.
  std::size_t sourceNodes = 0;
  {
    onnx::ModelProto model;
    BOOST_REQUIRE(model.ParseFromArray(fullCatalog.source.modelBytes.data(),
                                       static_cast<int>(fullCatalog.source.modelBytes.size())));
    sourceNodes = static_cast<std::size_t>(model.graph().node_size());
  }
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.graph.nodes.size(), sourceNodes);
  BOOST_CHECK_EQUAL(pipelineCatalog.catalog.model.graph.nodes.size(), sourceNodes);

  // Independent receipts: distinct candidates and layout identities, same
  // model/source/graph/initializer/manifest identity.
  BOOST_CHECK(fullPrepared.candidate.candidateDigest !=
              pipelinePrepared.candidate.candidateDigest);
  BOOST_CHECK_EQUAL(fullPrepared.candidate.graphDigest,
                    pipelinePrepared.candidate.graphDigest);
  BOOST_CHECK_EQUAL(fullCatalog.catalog.model.canonicalGraphDigest,
                    pipelineCatalog.catalog.model.canonicalGraphDigest);
  BOOST_TEST_MESSAGE("spec272 same-source layouts: source="
                     << fullCatalog.catalog.model.canonicalSourceDigest
                     << " graph=" << fullCatalog.catalog.model.canonicalGraphDigest
                     << " initializer="
                     << fullCatalog.catalog.model.canonicalInitializerDigest
                     << " manifest=" << fullCatalog.catalog.model.modelManifestDigest
                     << " fullCandidate=" << fullPrepared.candidate.candidateDigest
                     << " pipelineCandidate=" << pipelinePrepared.candidate.candidateDigest
                     << " slots=" << factSlots
                     << " boundary=" << expectedBoundary.size());
}

/** P1-2 negatives: a layout may not forge the shared source identity or hide a
 * cross-role tensor from the sealed handoff. */
BOOST_AUTO_TEST_CASE(RejectsForgedSameSourceAndUnsealedPipelineHandoff)
{
  const auto control = assemblyControl();
  const auto& pipelineCatalog = loadedExportedPipelineCatalog();
  const auto& fullCatalog = loadedExportedFullCatalog();
  const auto expectRejection = [&control] (const NativeJson& json,
                                           NativeCanonicalSource source,
                                           const std::string& needle,
                                           const std::string& what) {
    std::string message;
    try {
      (void)loadCatalogJson(json, std::move(source), control);
      message = "no rejection";
    }
    catch (const std::exception& error) {
      message = error.what();
    }
    BOOST_TEST_MESSAGE(what << ": " << message);
    BOOST_CHECK_MESSAGE(message.find(needle) != std::string::npos,
                        what << " must be rejected with '" << needle
                             << "', got: " << message);
  };
  // A catalog that pins another canonical graph identity than the source bytes
  // is refused before any candidate is published.
  {
    auto json = pipelineCatalog.json;
    json["source"]["canonical_graph_digest"] =
      std::string("sha256:") + std::string(64, '0');
    expectRejection(json, pipelineCatalog.source,
                    "deepseek source graph digest differs from the pinned catalog",
                    "forged canonical graph identity");
  }
  {
    auto json = fullCatalog.json;
    json["source"]["digest"] = std::string("sha256:") + std::string(64, '0');
    expectRejection(json, fullCatalog.source,
                    "request source bytes differ from pinned digest",
                    "forged source file digest");
  }
  // The pipeline layout must seal every crossing tensor; dropping the explicit
  // shared-Engram-tail epoch tensor is rejected.
  {
    auto json = pipelineCatalog.json;
    auto boundary = json["splitter"]["boundary_outputs"];
    NativeJson kept = NativeJson::array();
    for (const auto& name : boundary) {
      if (name.is_string() &&
          name.get<std::string>() == "role1.engram_tail.epoch")
        continue;
      kept.push_back(name);
    }
    json["splitter"]["boundary_outputs"] = std::move(kept);
    expectRejection(json, pipelineCatalog.source,
                    "unsealed handoff tensor",
                    "pipeline layout hiding the shared Engram tail");
  }
}

/** P1-1 negatives: a layout declaration that contradicts the sealed form is
 * rejected before any candidate or role is published. */
BOOST_AUTO_TEST_CASE(RejectsMalformedFullAndPipelineLayoutDeclarations)
{
  const auto& reference = toyReference();
  const auto control = assemblyControl();
  const auto& fullCatalog = loadedFullCatalogBundle();
  const auto& pipelineCatalog = loadedPipelineCatalogBundle();
  const auto expectRejection = [&control] (const NativeJson& json,
                                           NativeCanonicalSource source,
                                           const std::string& needle,
                                           const std::string& what) {
    std::string message;
    try {
      (void)loadCatalogJson(json, std::move(source), control);
      message = "no rejection";
    }
    catch (const std::exception& error) {
      message = error.what();
    }
    BOOST_TEST_MESSAGE(what << ": " << message);
    BOOST_CHECK_MESSAGE(message.find(needle) != std::string::npos,
                        what << " must be rejected with '" << needle
                             << "', got: " << message);
  };

  // A FULL layout has no cross-role handoff.
  {
    auto json = fullCatalog.json;
    json["splitter"]["boundary_outputs"] =
      std::vector<std::string>{"full.epoch_output.h"};
    expectRejection(json, fullCatalog.source,
                    "single-role FULL layout cannot declare a cross-role boundary",
                    "FULL layout declaring boundary_outputs");
  }
  // A FULL layout has no whole-layer cut either.
  {
    auto json = fullCatalog.json;
    json["splitter"]["layer_cut"] = 4;
    expectRejection(json, fullCatalog.source, "unknown field 'layer_cut'",
                    "FULL layout declaring a layer cut");
  }
  // A pipeline-shaped layout with one role but a two-role state map is refused.
  {
    auto json = pipelineCatalog.json;
    json["splitter"]["roles"] = std::vector<std::string>{ROLE0};
    json["splitter"]["input_ingress_role"] = ROLE0;
    json["splitter"]["result_egress_role"] = ROLE0;
    json["splitter"]["boundary_outputs"] = std::vector<std::string>{};
    json["splitter"].erase("layer_cut");
    const auto profile = json["splitter"]["resources_by_role"].at(ROLE0);
    json["splitter"]["resources_by_role"] = NativeJson{{ROLE0, profile}};
    json["splitter"]["artifact_digests_by_role"] =
      NativeJson{{ROLE0, json["splitter"]["artifact_digests_by_role"].at(ROLE0)}};
    json["splitter"]["fragment_digests_by_role"] =
      NativeJson{{ROLE0, json["splitter"]["fragment_digests_by_role"].at(ROLE0)}};
    expectRejection(json, pipelineCatalog.source,
                    "state map must cover exactly the 1 declared pipeline role",
                    "pipeline layout declaring roles=1");
  }
  // Cuts outside the model or across a declared compression group are illegal.
  {
    auto json = pipelineCatalog.json;
    json["splitter"]["layer_cut"] = 9;
    expectRejection(json, pipelineCatalog.source, "is outside the 8-layer model",
                    "pipeline layout with an out-of-range cut");
  }
  {
    auto json = pipelineCatalog.json;
    json["splitter"]["layer_cut"] = 2;
    expectRejection(json, pipelineCatalog.source,
                    "splits the compression group owned by layer 1",
                    "pipeline layout with a dependency-breaking cut");
  }

  // The splitter independently refuses a sealed FULL candidate that declares a
  // cross-role frontier: the catalog check is not the only guard.
  {
    const auto& loaded = fullCatalog.catalog;
    BOOST_REQUIRE(loaded.planningCache);
    const auto facts = DeepSeekV41Facts::fromJson(
      nativeCanonicalJson(fullCatalog.json.at("deepseek_v41")));
    auto broken = loaded.planningCache->candidates.front().candidate;
    broken.crossPartitionTensors = {"full.layer3.window_kv.next"};
    broken.candidateDigest = broken.computedDigest();
    deepseek::DeepSeekV41SplitStrategy strategy(
      broken, facts,
      [] (const std::vector<std::string>&, const std::vector<std::string>&,
          const NativeRequestControl&) {
        NativeSourceRegionBoundary boundary;
        boundary.identityDigest = digestOf("broken-full-region");
        return boundary;
      });
    NativeCandidateBudget budget{4, 60'000, 4};
    std::string message;
    try {
      (void)strategy.enumerate(loaded.model.descriptor, loaded.model.graph, budget);
      message = "no rejection";
    }
    catch (const std::exception& error) {
      message = error.what();
    }
    BOOST_TEST_MESSAGE("FULL splitter declaring a frontier: " << message);
    BOOST_CHECK(message.find("does not cross the roles") != std::string::npos ||
                message.find("cannot expose a cross-role frontier") != std::string::npos);
  }
}

/** P1-1: the catalog-sealed FULL plan executes on the real whole-model export.
 *
 * The plan, roles and state contract all come from the production catalog
 * receipt; only the artifact file is copied to a scratch anchor.  Prefill plus
 * three decode epochs are compared step by step with the independent reference.
 */
BOOST_AUTO_TEST_CASE(RunsTheCatalogSealedFullLayoutOnTheRealArtifact)
{
  const auto& reference = toyReference();
  const auto& implementation = reference.cases.at("main");
  const auto& fullCatalog = loadedFullCatalogBundle();
  const auto& loaded = fullCatalog.catalog;
  BOOST_REQUIRE(loaded.planningCache);
  BOOST_REQUIRE_EQUAL(loaded.planningCache->candidates.size(), 1U);
  const auto& preparedCandidate = loaded.planningCache->candidates.front();
  const auto& candidate = preparedCandidate.candidate;
  BOOST_REQUIRE_EQUAL(preparedCandidate.roles.size(), 1U);
  const auto facts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(fullCatalog.json.at("deepseek_v41")));
  const auto states = deepseek::buildDeepSeekV41StateContract(
    facts, candidate, preparedCandidate.roles);

  ScratchRoot scratch;
  const auto& fullMeta = reference.artifacts.at("full");
  // The maintained exporter declares seven window-cursor graph inputs that the
  // frozen graph never consumes (it shares one counter).  The generic ONNX
  // runner has no dead-declaration pass-through, so the executed copy of the
  // *same* graph drops only those unused input declarations: no node, weight,
  // output or arithmetic changes.  The plan still comes from the catalog receipt
  // sealed over the original export.
  auto bytes = readGeneratedArtifact(reference, "full");
  onnx::ModelProto normalized;
  BOOST_REQUIRE(normalized.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())));
  {
    std::map<std::string, std::size_t> consumers;
    for (const auto& node : normalized.graph().node())
      for (const auto& input : node.input())
        ++consumers[input];
    auto* inputs = normalized.mutable_graph()->mutable_input();
    for (int index = inputs->size() - 1; index >= 0; --index) {
      if (consumers.count(inputs->Get(index).name()) == 0)
        inputs->DeleteSubrange(index, 1);
    }
  }
  std::filesystem::create_directories(scratch.path() / "full-normalized");
  const auto normalizedPath = scratch.path() / "full-normalized" / "model.onnx";
  {
    const auto wire = normalized.SerializeAsString();
    std::ofstream output(normalizedPath, std::ios::binary);
    output.write(wire.data(), static_cast<std::streamsize>(wire.size()));
    if (!output) fail("cannot write the normalized full artifact");
  }
  const auto normalizedBytes = readFile(normalizedPath);
  const auto normalizedDigest =
    nativePlanningDigest(normalizedBytes.data(), normalizedBytes.size());
  BOOST_CHECK_EQUAL(static_cast<std::size_t>(normalized.graph().input_size()),
                    states.stateInputNames.size() + 1);
  const auto token = fullMeta.tokenInputName();
  const auto prepared = prepareRole(fullMeta, normalizedPath, normalizedDigest,
                                    preparedCandidate.roles.front(),
                                    candidate.executionPlan, states, token, true, 1,
                                    scratch.path());
  NumericStats stats;
  Comparator comparator(reference, stats);
  const auto typed = runPass(*prepared, "spec272-catalog-full-typed", false, implementation);
  for (const auto& step : implementation.stepsByArtifact.at("full"))
    stats.merge(compareStep(*prepared, step, typed.at(step.step), comparator, {}));
  reportStats("catalog FULL typed", stats);
  BOOST_CHECK_EQUAL(stats.failures, 0U);
  BOOST_CHECK_GT(stats.elements, 9000U);
  prepared->runner->releaseSessionState("spec272-catalog-full-typed");
}

/** Audit 4: the FULL single-role plan executes on the real whole-model artifact.
 *
 * This is the smallest executable slice: one V2 CALL_SUBGRAPH over the whole
 * generated graph, prefill plus three single-token decode epochs, compared step
 * by step with the independent C++ reference.
 */
BOOST_AUTO_TEST_CASE(RunsTheFullSingleRolePlanOnTheRealArtifact)
{
  const auto& reference = toyReference();
  const auto& implementation = reference.cases.at("main");
  const auto facts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(toyFactsJson(reference, false)));
  ScratchRoot scratch;
  const ArtifactFixture fixture(reference, "full", scratch.path());
  const auto role = roleFromArtifact(fixture.meta(), FULL_ROLE, 0, 8);
  const auto statesPlan = roleStatePlan(facts, fixture.meta(), "full", 0, 8);
  const auto candidate = candidateForLayout({role}, {statesPlan}, {});
  auto built = deepseek::buildDeepSeekV41ExecutionPlan(facts, candidate, {role},
                                                       "spec272-deepseek-full");
  BOOST_REQUIRE_EQUAL(built.plan.roles.size(), 1U);
  BOOST_REQUIRE_EQUAL(built.plan.steps.size(), 1U);
  BOOST_CHECK_EQUAL(built.plan.steps.front().operation, "CALL_SUBGRAPH");
  BOOST_CHECK(built.plan.steps.front().onnxNodeIndices.empty());
  BOOST_CHECK_EQUAL(built.plan.steps.front().localStateSlots.size(),
                    statesPlan.inputs.size());
  BOOST_CHECK(built.plan.dependencies.empty());
  BOOST_CHECK_EQUAL(built.states.stateInputNames.size(), statesPlan.inputs.size());
  BOOST_CHECK_EQUAL(built.plan.stageLayout.front().degree(), 1U);

  const auto token = fixture.meta().tokenInputName();
  const auto prepared = prepareRole(fixture.meta(), fixture.path(), fixture.digest(), role,
                                    built.plan, built.states, token, true, 1,
                                    scratch.path());
  // C5: the runner receives the explicit state metadata, including fixed-shape
  // cursor/window inputShape entries and no position policy.
  BOOST_CHECK_EQUAL(prepared->spec.metadata.at("statefulModel"), "true");
  BOOST_CHECK_EQUAL(prepared->spec.metadata.at("stateInputNames"),
                    [&] {
                      std::string joined;
                      for (const auto& name : built.states.stateInputNames) {
                        if (!joined.empty()) joined += ',';
                        joined += name;
                      }
                      return joined;
                    }());
  BOOST_CHECK_EQUAL(prepared->spec.metadata.at("stateSuccessorMap"),
                    built.states.stateSuccessorMap);
  BOOST_CHECK(prepared->spec.metadata.count("inputShape.full.layer0.window_cursor") == 1);
  BOOST_CHECK_EQUAL(prepared->spec.metadata.at("inputShape.full.layer0.window_cursor"), "1");
  BOOST_CHECK(prepared->spec.metadata.count("positionInputPolicy") == 0);

  NumericStats stats;
  Comparator comparator(reference, stats);
  const auto typed = runPass(*prepared, "spec272-full-typed", false, implementation);
  for (const auto& step : implementation.stepsByArtifact.at("full"))
    stats.merge(compareStep(*prepared, step, typed.at(step.step), comparator, {}));
  reportStats("full typed", stats);
  BOOST_CHECK_EQUAL(stats.failures, 0U);
  BOOST_CHECK_GT(stats.elements, 9000U);

  // Streaming resident state must agree with the typed path on logits and the
  // epoch boundary tensors (the opaque state handles are intentionally not
  // typed, mirroring T01's recorded behaviour).
  const auto streaming = runPass(*prepared, "spec272-full-streaming", true, implementation);
  NumericStats agreement;
  Comparator agreementComparator(reference, agreement);
  for (const auto& step : implementation.stepsByArtifact.at("full")) {
    for (const auto& name : fixture.meta().nonStateOutputs) {
      const auto& left = streaming.at(step.step).at(name);
      const auto& right = typed.at(step.step).at(name);
      BOOST_CHECK(left.elementType == right.elementType && left.shape == right.shape);
      if (left.elementType == TensorElementType::Bool) {
        BOOST_CHECK(left.payload == right.payload);
      }
      else if (left.elementType == TensorElementType::Int64) {
        agreement.merge(agreementComparator.discretes("stream-vs-typed " + name,
                                                       int64Values(left),
                                                       int64Values(right)));
      }
      else {
        agreement.merge(agreementComparator.floats("stream-vs-typed " + name,
                                                    floatValues(left), floatValues(right),
                                                    floatValues(right).size()));
      }
    }
  }
  reportStats("full streaming-vs-typed", agreement);
  BOOST_CHECK_EQUAL(agreement.failures, 0U);
  prepared->runner->releaseSessionState("spec272-full-streaming");
}

/** C5 negative: a request that swaps two same-dtype/same-shape successor pairs
 * must be rejected instead of silently feeding the wrong next-epoch tensor. */
BOOST_AUTO_TEST_CASE(RejectsASwappedSameShapeStateSuccessorPair)
{
  const auto& reference = toyReference();
  const auto facts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(toyFactsJson(reference, false)));
  ScratchRoot scratch;
  const ArtifactFixture fixture(reference, "full", scratch.path());
  const auto role = roleFromArtifact(fixture.meta(), FULL_ROLE, 0, 8);
  const auto statesPlan = roleStatePlan(facts, fixture.meta(), "full", 0, 8);
  const auto candidate = candidateForLayout({role}, {statesPlan}, {});
  const auto built = deepseek::buildDeepSeekV41ExecutionPlan(facts, candidate, {role},
                                                             "spec272-deepseek-full");
  // full.layer0.window_kv and full.layer1.window_kv are both float32[1,4,16].
  const auto layer0 = std::find(built.states.stateInputNames.begin(),
                                built.states.stateInputNames.end(),
                                "full.layer0.window_kv");
  const auto layer1 = std::find(built.states.stateInputNames.begin(),
                                built.states.stateInputNames.end(),
                                "full.layer1.window_kv");
  BOOST_REQUIRE(layer0 != built.states.stateInputNames.end());
  BOOST_REQUIRE(layer1 != built.states.stateInputNames.end());
  NativeGenerationExecutionContractV1 request;
  request.enabled = true;
  request.mode = "TOKEN_STREAMING";
  request.maxGeneratedTokens = 3;
  request.tokenInputName = fixture.meta().tokenInputName();
  request.stateInputNames = built.states.stateInputNames;
  request.stateOutputNames = built.states.stateOutputNames;
  std::vector<std::pair<std::string, std::string>> pairs;
  for (std::size_t index = 0; index < built.states.stateInputNames.size(); ++index)
    pairs.emplace_back(built.states.stateInputNames.at(index),
                       built.states.stateOutputNames.at(index));
  std::swap(pairs.at(static_cast<std::size_t>(layer0 - built.states.stateInputNames.begin())).second,
            pairs.at(static_cast<std::size_t>(layer1 - built.states.stateInputNames.begin())).second);
  request.stateSuccessorMap.clear();
  for (const auto& [input, output] : pairs) {
    if (!request.stateSuccessorMap.empty()) request.stateSuccessorMap += ',';
    request.stateSuccessorMap += input + '=' + output;
  }
  // The swapped map must not match the prepared successor contract.
  std::string message;
  try {
    deepseek::validateDeepSeekV41RequestStateContract(
      deepseek::deepSeekV41PreparedStateContract(candidate), request);
    message = "no rejection";
  }
  catch (const std::exception& error) {
    message = error.what();
  }
  BOOST_TEST_MESSAGE("spec272 swapped-successor rejection: " << message);
  BOOST_CHECK(message.find("successor") != std::string::npos ||
              message.find("order differs") != std::string::npos ||
              message.find("prepared state contract") != std::string::npos);
}

/** C5 negative: stale typed state feedback is numerically detectable.
 *
 * The whole-region runner owns graph I/O and state lineage, not token-stream
 * epoch ordering (T01 recorded that boundary).  Feeding the prefill state into a
 * later decode epoch therefore cannot be silently accepted as correct: the
 * comparison against the frozen reference must fail.  Phase ordering itself is
 * NativeEpochCoordinator's contract and is not re-proven here.
 */
BOOST_AUTO_TEST_CASE(DetectsSwappedTypedStateFeedbackNumerically)
{
  const auto& reference = toyReference();
  const auto& implementation = reference.cases.at("main");
  const auto facts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(toyFactsJson(reference, false)));
  ScratchRoot scratch;
  const ArtifactFixture fixture(reference, "full", scratch.path());
  const auto role = roleFromArtifact(fixture.meta(), FULL_ROLE, 0, 8);
  const auto statesPlan = roleStatePlan(facts, fixture.meta(), "full", 0, 8);
  const auto candidate = candidateForLayout({role}, {statesPlan}, {});
  const auto built = deepseek::buildDeepSeekV41ExecutionPlan(facts, candidate, {role},
                                                             "spec272-deepseek-full");
  const auto token = fixture.meta().tokenInputName();
  const auto prepared = prepareRole(fixture.meta(), fixture.path(), fixture.digest(), role,
                                    built.plan, built.states, token, true, 1,
                                    scratch.path());
  const auto steps = implementation.stepsByArtifact.at("full");
  // Execute prefill and one decode epoch normally.
  auto pass = runPass(*prepared, "spec272-swap-normal", false, implementation);
  const auto& staleStep = steps.at(2);
  RoleExecutionContext context;
  context.sessionId = "spec272-swap-normal";
  context.role = role.selectedRole;
  context.requestId = REQUEST_ID;
  context.providerBootId = PROVIDER_BOOT_ID;
  context.attemptEpoch = 1;
  context.inferenceEpoch = 2;
  context.activeStep =
    std::make_shared<const NativeExecutionStepSpec>(prepared->plan.steps.front());
  context.roleSteps =
    std::make_shared<const std::vector<NativeExecutionStepSpec>>(prepared->plan.steps);
  context.stepInputsBySlot.emplace(token,
    int64Input(token, {1, 1}, staleStep.inputIds));
  // Feed the prefill state outputs as if they were this epoch's predecessors.
  for (const auto& state : fixture.meta().states) {
    const auto& previous = pass.at(0).at(state.output);
    context.stepInputsBySlot.emplace(state.input, rebrand(previous, state.input));
  }
  const auto outputs = prepared->runner->run(context);
  NumericStats stats;
  Comparator comparator(reference, stats);
  // Compare the stale-epoch logits with the reference: a swapped/stale state
  // must be numerically visible, never silently equal.
  for (const auto& name : fixture.meta().nonStateOutputs) {
    if (!endsWith(name, ".logits")) continue;
    const auto actual = namedOutput(outputs, name);
    const auto& expected = staleStep.tensorFor(name);
    stats.merge(comparator.floats("stale logits", floatValues(actual),
                                  expected.values, expected.values.size()));
  }
  reportStats("stale-state logits", stats);
  BOOST_CHECK_GT(stats.failures, 0U);
  prepared->runner->releaseSessionState("spec272-swap-normal");
}

/** The user-facing acceptance slice: the two-role V2 plan runs prefill plus
 * single-token decode epochs on the real generated role artifacts through the
 * whole-region runner and ORT, with the h/pre_mix epoch handoff and every state
 * compared step by step with the independent C++ reference. */
BOOST_AUTO_TEST_CASE(RunsTheTwoRolePlanWithTheRealEpochHandoff)
{
  const auto& reference = toyReference();
  const auto& implementation = reference.cases.at("main");
  const auto facts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(toyFactsJson(reference, true)));
  ScratchRoot scratch;

  // Rename the exported boundary to the production-shared names: the request
  // token input is one name, and role0's epoch output is role1's epoch input.
  const std::vector<std::pair<std::string, std::string>> role0Renames{
    {"role0.input_ids", SHARED_TOKEN},
    {"role0.epoch_output.h", RENAMED_H},
    {"role0.epoch_output.pre_mix", RENAMED_PRE_MIX}};
  const std::vector<std::pair<std::string, std::string>> role1Renames{
    {"role1.input_ids", SHARED_TOKEN}};
  const std::vector<std::pair<std::string, std::string>> compareRenames{
    {"role0.epoch_output.h", RENAMED_H},
    {"role0.epoch_output.pre_mix", RENAMED_PRE_MIX}};
  const auto renamedBytes = [] (const std::vector<std::uint8_t>& bytes,
                                const std::vector<std::pair<std::string, std::string>>& renames) {
    onnx::ModelProto model;
    if (!model.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())))
      fail("cannot parse the generated role artifact");
    for (const auto& [from, to] : renames) renameTensor(model, from, to);
    const auto wire = model.SerializeAsString();
    return std::vector<std::uint8_t>(wire.begin(), wire.end());
  };
  const auto role0Wire = renamedBytes(
    readFile(reference.generatedRoot / reference.artifacts.at("role0").file), role0Renames);
  const auto role1Wire = renamedBytes(
    readFile(reference.generatedRoot / reference.artifacts.at("role1").file), role1Renames);
  std::filesystem::create_directories(scratch.path() / "role0");
  std::filesystem::create_directories(scratch.path() / "role1");
  const auto role0Path = scratch.path() / "role0" / "model.onnx";
  const auto role1Path = scratch.path() / "role1" / "model.onnx";
  {
    std::ofstream output0(role0Path, std::ios::binary);
    output0.write(reinterpret_cast<const char*>(role0Wire.data()),
                  static_cast<std::streamsize>(role0Wire.size()));
    std::ofstream output1(role1Path, std::ios::binary);
    output1.write(reinterpret_cast<const char*>(role1Wire.data()),
                  static_cast<std::streamsize>(role1Wire.size()));
  }
  const auto role0Digest = nativePlanningDigest(role0Wire.data(), role0Wire.size());
  const auto role1Digest = nativePlanningDigest(role1Wire.data(), role1Wire.size());

  const auto& role0Meta = reference.artifacts.at("role0");
  const auto& role1Meta = reference.artifacts.at("role1");
  const auto role0 = roleFromArtifact(role0Meta, ROLE0, 0, 4, role0Renames);
  const auto role1 = roleFromArtifact(role1Meta, ROLE1, 4, 8, role1Renames);
  const auto states0 = roleStatePlan(facts, role0Meta, "role0", 0, 4);
  const auto states1 = roleStatePlan(facts, role1Meta, "role1", 4, 8);
  const auto candidate = candidateForLayout({role0, role1}, {states0, states1},
                                            {RENAMED_H, RENAMED_PRE_MIX});
  auto built = deepseek::buildDeepSeekV41ExecutionPlan(facts, candidate, {role0, role1},
                                                       "spec272-deepseek-pipeline");
  BOOST_REQUIRE_EQUAL(built.plan.roles.size(), 2U);
  BOOST_REQUIRE_EQUAL(built.plan.steps.size(), 2U);
  BOOST_CHECK_EQUAL(built.plan.steps.at(0).localStateSlots.size(), states0.inputs.size());
  BOOST_CHECK_EQUAL(built.plan.steps.at(1).localStateSlots.size(), states1.inputs.size());
  BOOST_CHECK_EQUAL(built.plan.dependencies.size(), 2U);
  for (const auto& name : {RENAMED_H, RENAMED_PRE_MIX}) {
    const auto slot = std::find_if(built.plan.steps.at(1).inputSlots.begin(),
      built.plan.steps.at(1).inputSlots.end(),
      [&name] (const auto& value) { return value.slotId == name; });
    BOOST_REQUIRE(slot != built.plan.steps.at(1).inputSlots.end());
    BOOST_CHECK_EQUAL(slot->source, "REMOTE_STEP");
    BOOST_CHECK_EQUAL(slot->producerStepId, built.plan.steps.at(0).stepId);
  }
  for (const auto& step : built.plan.steps) {
    const auto token = std::find_if(step.inputSlots.begin(), step.inputSlots.end(),
      [] (const auto& slot) { return slot.slotId == SHARED_TOKEN; });
    BOOST_REQUIRE(token != step.inputSlots.end());
    BOOST_CHECK_EQUAL(token->source, "EPOCH_INPUT");
  }
  // One TOKEN_FEEDBACK control edge per token-consuming role.
  auto feedbackPlan = built.plan;
  deepseek::bindDeepSeekV41GenerationFeedback(
    feedbackPlan, ROLE1, SHARED_TOKEN, REQUEST_ID, 1,
    {{ROLE0, "/fixture/provider-0"}, {ROLE1, "/fixture/provider-1"}});
  std::set<std::string> feedbackConsumers;
  for (const auto& dependency : feedbackPlan.dependencies)
    if (dependency.operationKind == "TOKEN_FEEDBACK")
      feedbackConsumers.insert(dependency.consumers.front());
  BOOST_CHECK_EQUAL(feedbackConsumers.size(), 2U);

  const auto prepared0 = prepareRole(role0Meta, role0Path, role0Digest, role0,
                                     feedbackPlan, built.states, SHARED_TOKEN, false, 1,
                                     scratch.path());
  const auto prepared1 = prepareRole(role1Meta, role1Path, role1Digest, role1,
                                     feedbackPlan, built.states, SHARED_TOKEN, true, 1,
                                     scratch.path());
  NumericStats stats;
  Comparator comparator(reference, stats);
  const auto role0Pass = runPass(*prepared0, "spec272-role0-typed", false, implementation,
                                 nullptr, role0Renames);
  const auto role1Pass = runPass(*prepared1, "spec272-role1-typed", false, implementation,
                                 &role0Pass, role1Renames);
  for (const auto& step : implementation.stepsByArtifact.at("role0")) {
    stats.merge(compareStep(*prepared0, step, role0Pass.at(step.step), comparator,
                            compareRenames));
    stats.merge(compareStep(*prepared1,
                            implementation.stepsByArtifact.at("role1").at(
                              static_cast<std::size_t>(step.step)),
                            role1Pass.at(step.step), comparator, {}));
  }
  reportStats("two-role typed", stats);
  BOOST_CHECK_EQUAL(stats.failures, 0U);
  BOOST_CHECK_GT(stats.elements, 4U * 2000U);

  // Streaming resident state must agree with the typed path on the exposed
  // logits and stage boundary tensors for both roles.
  const auto role0Stream = runPass(*prepared0, "spec272-role0-streaming", true,
                                   implementation, nullptr, role0Renames);
  const auto role1Stream = runPass(*prepared1, "spec272-role1-streaming", true,
                                   implementation, &role0Stream, role1Renames);
  NumericStats agreement;
  Comparator agreementComparator(reference, agreement);
  const auto compareExposed = [&] (const ArtifactRef& meta, const PassOutputs& left,
                                   const PassOutputs& right) {
    for (const auto& step : implementation.stepsByArtifact.at(meta.id)) {
      for (const auto& name : meta.nonStateOutputs) {
        const auto& a = left.at(step.step).at(name);
        const auto& b = right.at(step.step).at(name);
        BOOST_CHECK(a.elementType == b.elementType && a.shape == b.shape);
        if (a.elementType == TensorElementType::Bool) {
          BOOST_CHECK(a.payload == b.payload);
        }
        else if (a.elementType == TensorElementType::Int64) {
          agreement.merge(agreementComparator.discretes(
            "stream-vs-typed " + name, int64Values(a), int64Values(b)));
        }
        else {
          agreement.merge(agreementComparator.floats(
            "stream-vs-typed " + name, floatValues(a), floatValues(b),
            floatValues(b).size()));
        }
      }
    }
  };
  compareExposed(role0Meta, role0Stream, role0Pass);
  compareExposed(role1Meta, role1Stream, role1Pass);
  reportStats("two-role streaming-vs-typed", agreement);
  BOOST_CHECK_EQUAL(agreement.failures, 0U);
  prepared0->runner->releaseSessionState("spec272-role0-streaming");
  prepared1->runner->releaseSessionState("spec272-role1-streaming");
}

// ------------------------------------------------------------ request admission

/** Outcome of one production planner call through the DeepSeek generation gate. */
struct GenerationGateOutcome
{
  bool threw = false;
  std::string message;
};

/** Minimal valid P1-2 admission fixture; the DeepSeek gate runs before it. */
NativeOfferAdmission
fixtureOfferAdmission()
{
  const std::string seed(32, 'a');
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
    EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
      reinterpret_cast<const unsigned char*>(seed.data()), seed.size()),
    EVP_PKEY_free);
  if (!key) fail("cannot create the fixture Ed25519 key");
  std::array<unsigned char, 32> raw{};
  std::size_t length = raw.size();
  if (EVP_PKEY_get_raw_public_key(key.get(), raw.data(), &length) != 1)
    fail("cannot export the fixture Ed25519 public key");
  const auto keyId = nativePlanningDigest(
    std::string(reinterpret_cast<const char*>(raw.data()), raw.size()));
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
  if (!bio || PEM_write_bio_PUBKEY(bio.get(), key.get()) != 1)
    fail("cannot encode the fixture Ed25519 public key");
  char* data = nullptr;
  const auto size = BIO_get_mem_data(bio.get(), &data);
  const std::string pem(data, static_cast<std::size_t>(size));
  const auto candidateDigest = digestOf("fixture-candidate");
  const NativeJson policy{
    {"schema", "spec180-provider-offer-trust-v1"},
    {"candidateId", "fixture-candidate"},
    {"candidateDigest", candidateDigest},
    {"trustSchema", "/fixture/trust"},
    {"entries", NativeJson::array({NativeJson{
      {"provider", "/fixture/provider"},
      {"service", "/fixture/service"},
      {"keyLocatorPrefix", "/fixture/provider/KEY/ksk"},
      {"signerKeyId", keyId},
      {"certificateName", "/fixture/provider/KEY/ksk/cert-1"}}})}};
  return NativeOfferAdmission(nativeCanonicalJson(policy), {{keyId, pem}},
                              candidateDigest);
}

GenerationGateOutcome
runPlannerGenerationGate(const NativeRequestCatalog& catalog,
                         const NativeJson& catalogJson,
                         const std::vector<std::int64_t>& prefill,
                         const NativeGenerationExecutionContractV1& generation,
                         const std::string& requestId)
{
  const auto facts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(catalogJson.at("deepseek_v41")));
  const auto& model = catalog.model;
  NativeApplicationInput application;
  application.taskName = "task";
  application.inputSchemaDigest = model.descriptor.adapter.inputSchemaDigest;
  application.optionsSchemaDigest = model.descriptor.adapter.optionsSchemaDigest;
  application.payload =
    int64Input(facts.generation.tokenInputName, {1, static_cast<std::int64_t>(prefill.size())},
               prefill).payload;
  NativeRequestContract contract;
  contract.serviceName = "/fixture/service";
  contract.taskName = "task";
  contract.adapterName = model.descriptor.adapterId;
  contract.adapterDescriptorDigest = model.descriptor.adapter.descriptorDigest();
  contract.adapterCompositionDigest = digestOf("composition");
  contract.taskDescriptorDigest = digestOf("task-descriptor");
  contract.generationMode = "TOKEN_STREAMING";
  contract.tokenizerDigest = digestOf("tokenizer");
  const auto epochNow = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  const auto wireDeadlineMs = epochNow + 60000;
  const auto encoded = encodeNativeRequestEnvelope(model.descriptor, application, contract,
    requestId, 1, wireDeadlineMs);
  NativePreSplitFirstPlacement placement;
  auto registry = std::make_shared<NativeAdapterRegistry>();
  registry->freeze();
  NativeRequestPreparation preparation(registry);
  const auto admission = fixtureOfferAdmission();
  NativeRequestRuntime runtime;
  runtime.contract = contract;
  runtime.planningCache = catalog.planningCache;
  runtime.budget.maxCandidates = 4;
  NativeRequestOptions options;
  options.generation = generation;
  ndn_service_framework::CollaborationAckClosure closure;
  closure.requestId = ndn::Name(requestId);
  closure.digest = digestOf("ack");
  auto cancelled = std::make_shared<std::atomic<bool>>(false);
  NativeRequestControl control{requestId, 1,
    std::chrono::steady_clock::now() + std::chrono::seconds(30),
    [cancelled] { return cancelled->load(); }};
  try {
    (void)planNativeRequestCooperative(runtime, options, model, encoded, *catalog.cooperativeSplitter, placement,
                            preparation, admission, closure, control, wireDeadlineMs,
                            cancelled, nullptr, nullptr);
    return {};
  }
  catch (const std::exception& error) {
    return {true, error.what()};
  }
}

/** The frozen generation contract of one catalog, with a valid baseline request. */
NativeGenerationExecutionContractV1
baselineGeneration(const DeepSeekV41Facts& facts)
{
  NativeGenerationExecutionContractV1 generation;
  generation.enabled = true;
  generation.mode = "TOKEN_STREAMING";
  generation.maxGeneratedTokens = 3;
  generation.tokenInputName = facts.generation.tokenInputName;
  generation.stateInputNames = {};
  generation.stateOutputNames = {};
  generation.positionInputPolicy = "";
  generation.eosTokenIds = facts.generation.eosTokenIds;
  generation.tokenizerDigest = digestOf("tokenizer");
  generation.samplingMode = "Greedy";
  generation.samplingDigest = digestOf("sampling");
  return generation;
}

/** P1-2: the production planner rejects every request that rewrites a sealed
 * DeepSeek generation fact, and accepts the frozen request.
 *
 * The gate runs before ACK/offer admission, so a passing request reaches the
 * next planner gate (the runtime/ACK binding check, which this synthetic
 * fixture intentionally does not satisfy).  Every negative case is a real
 * `planNativeRequest` call, not a helper-only unit.
 */
BOOST_AUTO_TEST_CASE(PlannerEnforcesTheFrozenDeepSeekGenerationContract)
{
  const auto& reference = toyReference();
  const auto& fullCatalog = loadedFullCatalogBundle();
  const auto& loaded = fullCatalog.catalog;
  const auto facts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(fullCatalog.json.at("deepseek_v41")));
  const std::vector<std::int64_t> prefill{0, 3, 7, 11, 19, 23, 5};
  const auto generation = baselineGeneration(facts);
  const auto expectRejection = [&] (const NativeGenerationExecutionContractV1& request,
                                    const std::vector<std::int64_t>& tokens,
                                    const std::string& needle, const std::string& what) {
    const auto outcome = runPlannerGenerationGate(loaded, fullCatalog.json, tokens, request,
                                                  "/fixture/deepseek-gate");
    BOOST_TEST_MESSAGE(what << ": " << outcome.message);
    BOOST_CHECK_MESSAGE(outcome.threw, what << " must be rejected");
    BOOST_CHECK_MESSAGE(outcome.message.find(needle) != std::string::npos,
                        what << " must be rejected with '" << needle
                             << "', got: " << outcome.message);
  };

  // Positive: the frozen request passes the generation gate and the planner
  // proceeds to its next (unfulfilled) admission requirement.
  {
    const auto outcome = runPlannerGenerationGate(loaded, fullCatalog.json, prefill,
                                                  generation, "/fixture/deepseek-gate");
    BOOST_TEST_MESSAGE("frozen DeepSeek request: " << outcome.message);
    BOOST_CHECK(outcome.threw);
    BOOST_CHECK_MESSAGE(outcome.message.find("deepseek generation") == std::string::npos,
                        "the frozen request must not be rejected: " << outcome.message);
    BOOST_CHECK_MESSAGE(
      outcome.message.find("native request runtime/ACK binding is incomplete") !=
        std::string::npos,
      "the frozen request must pass the generation gate: " << outcome.message);
  }
  // EOS rewritten to the expected first token: generation would stop early.
  {
    auto request = generation;
    request.eosTokenIds = {60};
    expectRejection(request, prefill, "EOS list differs from the frozen stop contract",
                    "request EOS 60 instead of the frozen EOS 1");
  }
  // Token outside the frozen vocabulary.
  {
    auto tokens = prefill;
    tokens.at(2) = 200;
    expectRejection(generation, tokens, "outside the frozen vocabulary bound",
                    "prefill token 200 outside the 64-token vocabulary");
  }
  // Non-empty position policy on a graph-cursor model.
  {
    auto request = generation;
    request.positionInputPolicy = "qwen-position-v1";
    expectRejection(request, prefill,
                    "rewrites the frozen graph-internal cursor convention",
                    "request-declared position policy");
  }
  // Token input renamed.
  {
    auto request = generation;
    request.tokenInputName = "input_ids";
    expectRejection(request, prefill, "differs from the frozen", "renamed token input");
  }
  // Prefill longer than the sealed context.
  {
    const std::vector<std::int64_t> longPrefill(33, 3);
    expectRejection(generation, longPrefill,
                    "prefill length 33 exceeds the frozen context limit 32",
                    "prefill longer than the sealed context");
  }
}

/** P1-2: the request-time byte consumer charges symbolic cross-role and token
 * tensors at the sealed context limit instead of one element.
 *
 * The prepare-time splitter cap sees a symbolic dimension as one; the same
 * layout with a reduced sealed byte cap therefore loads, and only the
 * request-time check refuses the frozen request.
 */
BOOST_AUTO_TEST_CASE(PlannerChargesDeepSeekRequestInputBytesAtTheSealedContextLimit)
{
  const auto& reference = toyReference();
  const auto control = assemblyControl();
  const auto merged = mergeToyArtifacts(reference, reference.generatedRoot);
  const auto pipelineCatalog = makeMergedCatalog(reference, merged, control);
  auto capped = pipelineCatalog;
  auto factsJson = capped.json.at("deepseek_v41");
  factsJson["nonModelInputMaxBytes"] = 12'000U;
  const auto refreshed = DeepSeekV41Facts::fromJson(nativeCanonicalJson(factsJson));
  capped.json["deepseek_v41"] = factsJson;
  capped.json["splitter"]["facts_digest"] = refreshed.digest();
  const auto loaded = loadMergedCatalog(capped, control);
  const auto facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(factsJson));
  const auto generation = baselineGeneration(facts);
  const std::vector<std::int64_t> prefill{0, 3, 7, 11, 19, 23, 5};
  const auto outcome = runPlannerGenerationGate(loaded, capped.json, prefill, generation,
                                                "/fixture/deepseek-bytes");
  BOOST_TEST_MESSAGE("sealed byte cap request: " << outcome.message);
  BOOST_CHECK(outcome.threw);
  BOOST_CHECK_MESSAGE(outcome.message.find("non-model inputs need") != std::string::npos,
                      "the request must be refused by the byte cap: " << outcome.message);
  BOOST_CHECK_MESSAGE(outcome.message.find("bytes at the sealed context limit 32") !=
                        std::string::npos,
                      "symbolic tensors must be charged at the context limit: " <<
                        outcome.message);
  BOOST_CHECK_MESSAGE(outcome.message.find("over the sealed cap 12000") != std::string::npos,
                      "the rejection must name the sealed cap: " << outcome.message);

  // Control: the same layout and request under its original cap pass the gate.
  const auto& uncappedBundle = loadedPipelineCatalogBundle();
  const auto uncappedFacts = DeepSeekV41Facts::fromJson(
    nativeCanonicalJson(uncappedBundle.json.at("deepseek_v41")));
  const auto accepted = runPlannerGenerationGate(
    uncappedBundle.catalog, uncappedBundle.json, prefill,
    baselineGeneration(uncappedFacts), "/fixture/deepseek-bytes");
  BOOST_TEST_MESSAGE("uncapped byte cap request: " << accepted.message);
  BOOST_CHECK(accepted.threw);
  BOOST_CHECK_MESSAGE(accepted.message.find("deepseek generation") == std::string::npos,
                      "the uncapped request must pass the generation gate: " <<
                        accepted.message);
}

BOOST_AUTO_TEST_CASE(DeepSeekToyRankProjectionsMatchTheUncutFp32MatMul)
{
  const auto& reference = toyReference();
  const auto source = readFile(reference.generatedRoot / "deepseek_v41_toy_source_t03.onnx");
  onnx::ModelProto full;
  BOOST_REQUIRE(full.ParseFromArray(source.data(), static_cast<int>(source.size())));
  ScratchRoot scratch;
  const auto facts = readJson(reference.generatedRoot / "facts.json");
  using Kind = deepseek::DeepSeekV41ShardAxisKind;
  struct Projection
  {
    const char* name;
    Kind axisKind;
    const char* extent;
    const char* unitWidth;
    bool rowParallel;
  };
  const std::vector<Projection> projections{
    {"L0.wo_b", Kind::OUTPUT_GROUPS, "config.o_groups", "config.o_lora_rank", true},
    {"L0.wq_b", Kind::QUERY_HEADS, "config.n_heads", "config.head_dim", false},
    {"L1.idx.wq_b", Kind::INDEX_HEADS, "config.index_n_heads", "config.index_head_dim", false},
    {"L1.idx.weights", Kind::INDEX_HEADS, "config.index_n_heads", nullptr, false},
    {"L0.moe.shared.w1", Kind::INTERMEDIATE, "config.moe_inter_dim", nullptr, false},
    {"L0.moe.shared.w3", Kind::INTERMEDIATE, "config.moe_inter_dim", nullptr, false},
    {"L0.moe.shared.w2", Kind::INTERMEDIATE, "config.moe_inter_dim", nullptr, true}};
  // Bind the logical head/group/channel units to the actual FP32 weight dimension.
  for (const auto& projection : projections) {
    const auto* weightName = projection.name;
    BOOST_TEST_CONTEXT(weightName) {
      const auto rowParallel = projection.rowParallel;
      const std::uint32_t axis = rowParallel ? 0 : 1;
      const auto& initializers = full.graph().initializer();
      const auto weight = std::find_if(initializers.begin(), initializers.end(),
        [weightName] (const auto& tensor) { return tensor.name() == weightName; });
      BOOST_REQUIRE(weight != initializers.end());
      BOOST_REQUIRE_EQUAL(weight->data_type(), onnx::TensorProto::FLOAT);
      BOOST_REQUIRE_EQUAL(weight->dims_size(), 2);
      const auto inputs = weight->dims(0);
      const auto outputs = weight->dims(1);
      std::vector<float> weights(inputs * outputs);
      BOOST_REQUIRE_EQUAL(weight->raw_data().size(), weights.size() * sizeof(float));
      std::memcpy(weights.data(), weight->raw_data().data(), weight->raw_data().size());

      deepseek::DeepSeekV41ParallelFacts geometry;
      geometry.legalDegrees = {1, 2};
      geometry.blockMultiple = 1;
      geometry.expertParallel = {8, 2, 1};
      const auto extent = facts.get<std::uint64_t>(projection.extent);
      const auto unitWidth = projection.unitWidth ? facts.get<std::uint64_t>(projection.unitWidth) : 1;
      const auto* axisName = deepseek::toString(projection.axisKind);
      geometry.shardableAxes.push_back({axisName, projection.axisKind, extent, 1, false, false});
      const std::vector<deepseek::DeepSeekV41TensorSpec> tensors{
        {weightName, sizeof(float), {static_cast<std::uint64_t>(inputs),
          static_cast<std::uint64_t>(outputs)}, axisName, axis, unitWidth}};
      const auto partitions = deepseek::nativeDeepSeekRankWeightPlan(geometry, 2, tensors);
      BOOST_REQUIRE_EQUAL(partitions.size(), 2U);
      BOOST_CHECK_EQUAL(partitions[1].slices.front().begin, extent / 2 * unitWidth);

      for (const std::int64_t tokens : {7, 1}) {
        const auto run = [&] (const deepseek::DeepSeekV41RankWeightPlan* rank) {
          onnx::ModelProto graph;
          graph.set_ir_version(7);
          graph.add_opset_import()->set_version(13);
          auto& body = *graph.mutable_graph();
          body.set_name("deepseek-fp32-projection");
          *body.add_initializer() = *weight;
          const auto setPort = [tokens] (onnx::ValueInfoProto* port, const char* name,
                                         std::int64_t width) {
            port->set_name(name);
            auto* type = port->mutable_type()->mutable_tensor_type();
            type->set_elem_type(onnx::TensorProto::FLOAT);
            type->mutable_shape()->add_dim()->set_dim_value(tokens);
            type->mutable_shape()->add_dim()->set_dim_value(width);
          };
          const auto inputWidth = rank && rowParallel ? inputs / 2 : inputs;
          const auto outputWidth = rank && !rowParallel ? outputs / 2 : outputs;
          setPort(body.add_input(), "x", inputWidth);
          setPort(body.add_output(), "y", outputWidth);
          auto& matmul = *body.add_node();
          matmul.set_op_type("MatMul");
          matmul.add_input("x");
          matmul.add_input(weightName);
          matmul.add_output("y");
          const auto encoded = graph.SerializeAsString();
          const auto artifact = rank
            ? deepseek::nativeMaterializeRankOnnx({encoded.begin(), encoded.end()},
                deepseek::nativeRankArtifactSlices(*rank, tensors))
            : std::vector<std::uint8_t>{encoded.begin(), encoded.end()};
          const auto role = rank ? std::to_string(rank->rank) : std::string("full");
          const auto path = scratch.path() / (std::string(weightName) + "-" + role + ".onnx");
          ScratchCopy file(path, artifact);
          NativeModelRunnerSpec spec;
          spec.role = role;
          spec.kind = "onnx";
          spec.backend = "onnxruntime-cpu";
          spec.path = path.string();
          spec.metadata = {{"inputNames", "x"}, {"outputNames", "y"},
                           {"forceOutputBundle", "true"}, {"outputBundleScope", "y"}};
          OnnxRuntimeModelRunner runner(spec);
          RoleExecutionContext context;
          context.role = role;
          const auto offset = rank && rowParallel
            ? static_cast<std::int64_t>(rank->slices.front().begin) : 0;
          NamedTensor input{"x", TensorElementType::Float32, {tokens, inputWidth}, {}};
          input.payload.resize(tokens * inputWidth * sizeof(float));
          for (std::int64_t t = 0; t < tokens; ++t) {
            for (std::int64_t i = 0; i < inputWidth; ++i) {
              const float value = static_cast<float>((t + i + offset) % 11 - 5) / 8;
              std::memcpy(input.payload.data() + (t * inputWidth + i) * sizeof(float),
                          &value, sizeof(float));
            }
          }
          context.inputsByScope.emplace("x", makeEncodedTensorBundle("x", {std::move(input)}));
          return runner.run(context).at("y");
        };

        const auto uncut = floatValues(decodeSingle(run(nullptr), "uncut projection"));
        const std::array<TensorBundle, 2> partials{run(&partitions[0]), run(&partitions[1])};
        const auto rank0 = floatValues(decodeSingle(partials[0], "rank zero"));
        const auto rank1 = floatValues(decodeSingle(partials[1], "rank one"));
        const auto observed = rowParallel ? floatValues(decodeSingle(sumTensorBundleViews("y",
          {decodeTensorBundleViews(partials[0]), decodeTensorBundleViews(partials[1])}),
          "summed projection")) : std::vector<double>{};
        BOOST_REQUIRE_EQUAL(uncut.size(), tokens * outputs);
        BOOST_REQUIRE_EQUAL(rank0.size(), rank1.size());
        BOOST_REQUIRE_EQUAL(rank0.size(), tokens * (rowParallel ? outputs : outputs / 2));
        if (rowParallel)
          BOOST_REQUIRE_EQUAL(observed.size(), uncut.size());
        for (std::int64_t t = 0; t < tokens; ++t) {
          for (std::int64_t out = 0; out < outputs; ++out) {
            double want = 0;
            for (std::int64_t i = 0; i < inputs; ++i)
              want += ((t + i) % 11 - 5) / 8.0 * weights[i * outputs + out];
            const auto index = t * outputs + out;
            const auto shardIndex = t * (outputs / 2) + out % (outputs / 2);
            const auto split = rowParallel ? observed.at(index) :
              (out < outputs / 2 ? rank0.at(shardIndex) : rank1.at(shardIndex));
            const auto tolerance = FROZEN_ATOL + FROZEN_RTOL * std::abs(want);
            BOOST_CHECK_SMALL(uncut.at(index) - want, tolerance);
            BOOST_CHECK_SMALL(split - want, tolerance);
          }
        }
      }
    }
  }
}

BOOST_AUTO_TEST_CASE(DeepSeekToySharedExpertCallReducesBothRankPartials)
{
  const auto& reference = toyReference();
  NativeCanonicalSource source;
  source.modelBytes = readFile(reference.generatedRoot / "deepseek_v41_toy_source_t03.onnx");
  onnx::ModelProto frozen;
  BOOST_REQUIRE(frozen.ParseFromArray(source.modelBytes.data(), source.modelBytes.size()));
  const auto& graph = frozen.graph();
  const auto facts = readJson(reference.generatedRoot / "facts.json");
  const auto intermediate = facts.get<std::uint64_t>("config.moe_inter_dim");
  const auto limit = facts.get<double>("config.swiglu_limit");
  const std::array<std::string, 3> names{"L0.moe.shared.w1", "L0.moe.shared.w3",
                                         "L0.moe.shared.w2"};
  const auto* axis = deepseek::toString(deepseek::DeepSeekV41ShardAxisKind::INTERMEDIATE);
  std::array<std::uint64_t, 3> projections{};
  std::array<std::vector<float>, 3> weights;
  std::vector<deepseek::DeepSeekV41TensorSpec> tensors;
  std::uint64_t width = 0;
  for (std::size_t i = 0; i < names.size(); ++i) {
    const auto tensor = std::find_if(graph.initializer().begin(), graph.initializer().end(),
      [&] (const auto& value) { return value.name() == names[i]; });
    BOOST_REQUIRE(tensor != graph.initializer().end());
    BOOST_REQUIRE_EQUAL(tensor->data_type(), onnx::TensorProto::FLOAT);
    BOOST_REQUIRE_EQUAL(tensor->dims_size(), 2);
    const std::uint32_t dimension = i == 2 ? 0 : 1;
    if (i == 0) width = tensor->dims(0);
    BOOST_REQUIRE_EQUAL(tensor->dims(dimension), intermediate);
    BOOST_REQUIRE_EQUAL(tensor->dims(1 - dimension), width);
    weights[i].resize(width * intermediate);
    BOOST_REQUIRE_EQUAL(tensor->raw_data().size(), weights[i].size() * sizeof(float));
    std::memcpy(weights[i].data(), tensor->raw_data().data(), tensor->raw_data().size());
    tensors.push_back({names[i], sizeof(float),
                      {static_cast<std::uint64_t>(tensor->dims(0)),
                       static_cast<std::uint64_t>(tensor->dims(1))}, axis, dimension, 1});
    std::vector<std::uint64_t> uses;
    for (int index = 0; index < graph.node_size(); ++index) {
      const auto& node = graph.node(index);
      if (std::find(node.input().begin(), node.input().end(), names[i]) != node.input().end()) {
        BOOST_REQUIRE_EQUAL(node.op_type(), "MatMul");
        BOOST_REQUIRE_EQUAL(node.input(1), names[i]);
        uses.push_back(index);
      }
    }
    BOOST_REQUIRE_EQUAL(uses.size(), 1);
    projections[i] = uses.front();
  }
  const auto& inputName = graph.node(projections[0]).input(0);
  BOOST_REQUIRE_EQUAL(graph.node(projections[1]).input(0), inputName);
  BOOST_REQUIRE(projections[0] < projections[1] && projections[1] < projections[2]);
  const auto& outputName = graph.node(projections[2]).output(0);
  std::vector<std::uint64_t> nodes;
  for (auto index = projections[0]; index <= projections[2]; ++index)
    nodes.push_back(index);
  const std::vector<std::variant<std::int64_t, std::string>> shape{
    std::string("tokens"), static_cast<std::int64_t>(width)};
  const NativeAssemblyControl control{std::chrono::steady_clock::now() + std::chrono::seconds(10),
                                      [] {}, 16U << 20, 16U << 20};
  const auto producer = deriveNativeCanonicalMaterialManifest(source, control);
  const auto wire = producer->canonicalJson();
  NativeCanonicalSource selected;
  selected.materialManifest = parseNativeCanonicalMaterialManifest({wire.begin(), wire.end()});
  const auto closure = selectNativeCanonicalMaterialPayloads(
    *selected.materialManifest, nodes, {}, control.requireActive);
  for (const auto& payload : producer->payloads) {
    if (closure.count(payload.payloadId) != 0)
      selected.materialPayloads.push_back(payload);
  }
  const auto fullCall = materializeNativeCanonicalModel(
    selected, nodes, {{inputName, "float32", shape}}, {{outputName, "float32", shape}}, control);
  deepseek::DeepSeekV41ParallelFacts geometry;
  geometry.legalDegrees = {1, 2};
  geometry.blockMultiple = 1;
  geometry.expertParallel = {8, 2, 1};
  geometry.shardableAxes = {
    {axis, deepseek::DeepSeekV41ShardAxisKind::INTERMEDIATE, intermediate, 1, false, false}};
  const auto partitions = deepseek::nativeDeepSeekRankWeightPlan(geometry, 2, tensors);
  BOOST_REQUIRE_EQUAL(partitions.size(), 2);
  ScratchRoot scratch;
  const auto load = [&] (const auto& bytes, const std::string& name) {
    const auto path = scratch.path() / (name + ".onnx");
    ScratchCopy file(path, bytes);
    NativeModelRunnerSpec spec;
    spec.role = name;
    spec.kind = "onnx";
    spec.backend = "onnxruntime-cpu";
    spec.path = path.string();
    spec.metadata = {{"inputShape." + inputName, "1," + std::to_string(width)},
                     {"forceOutputBundle", "true"}, {"outputBundleScope", outputName}};
    return std::make_shared<OnnxRuntimeModelRunner>(spec);
  };
  const auto full = load(fullCall, "shared-full");
  const auto rank0 = load(deepseek::nativeMaterializeRankOnnx(
    fullCall, deepseek::nativeRankArtifactSlices(partitions[0], tensors)), "shared-rank0");
  const auto rank1 = load(deepseek::nativeMaterializeRankOnnx(
    fullCall, deepseek::nativeRankArtifactSlices(partitions[1], tensors)), "shared-rank1");
  const auto half = partitions[0].slices.front().end;
  BOOST_REQUIRE_EQUAL(half * 2, intermediate);

  for (const std::int64_t tokens : {7, 1}) {
    std::vector<float> input(tokens * width);
    for (std::size_t index = 0; index < input.size(); ++index)
      input[index] = (static_cast<int>(index % 17) - 8) / 8.0f;
    NamedTensor tensor{inputName, TensorElementType::Float32,
                       {tokens, static_cast<std::int64_t>(width)},
                       std::vector<std::uint8_t>(input.size() * sizeof(float))};
    std::memcpy(tensor.payload.data(), input.data(), tensor.payload.size());
    RoleExecutionContext context;
    context.inputsByScope.emplace(inputName, makeEncodedTensorBundle(inputName, {std::move(tensor)}));
    const auto run = [&] (const auto& runner, const std::string& name) {
      context.role = name;
      return runner->run(context).at(outputName);
    };
    const auto uncut = floatValues(decodeSingle(run(full, "shared-full"), "shared expert"));
    const auto left = run(rank0, "shared-rank0");
    const auto right = run(rank1, "shared-rank1");
    const auto combined = sumTensorBundleViews(outputName,
      {decodeTensorBundleViews(left), decodeTensorBundleViews(right)});
    const auto reduced = floatValues(decodeSingle(combined, "reduced shared expert"));
    const auto leftValues = floatValues(decodeSingle(left, "shared rank zero"));
    const auto rightValues = floatValues(decodeSingle(right, "shared rank one"));
    BOOST_REQUIRE_EQUAL(uncut.size(), input.size());
    BOOST_REQUIRE_EQUAL(reduced.size(), input.size());
    BOOST_REQUIRE_EQUAL(leftValues.size(), input.size());
    BOOST_REQUIRE_EQUAL(rightValues.size(), input.size());
    for (std::int64_t token = 0; token < tokens; ++token) {
      std::vector<double> active(intermediate);
      for (std::size_t unit = 0; unit < intermediate; ++unit) {
        double gate = 0;
        double up = 0;
        for (std::size_t i = 0; i < width; ++i) {
          const double value = input[token * width + i];
          gate += value * weights[0][i * intermediate + unit];
          up += value * weights[1][i * intermediate + unit];
        }
        gate = std::min(gate, limit);
        up = std::clamp(up, -limit, limit);
        active[unit] = gate / (1 + std::exp(-gate)) * up;
      }
      for (std::size_t output = 0; output < width; ++output) {
        std::array<double, 2> partial{};
        for (std::size_t unit = 0; unit < intermediate; ++unit)
          partial[unit / half] += active[unit] * weights[2][unit * width + output];
        const auto index = token * width + output;
        const double expected = partial[0] + partial[1];
        const auto check = [] (double observed, double want) {
          BOOST_CHECK_SMALL(observed - want, FROZEN_ATOL + FROZEN_RTOL * std::abs(want));
        };
        check(leftValues[index], partial[0]);
        check(rightValues[index], partial[1]);
        check(uncut[index], expected);
        check(reduced[index], expected);
      }
    }
  }
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(Spec273DeepSeekRankPlan)

BOOST_AUTO_TEST_CASE(PreparesTheRankCatalogThroughTheNativeRequesterEntry)
{
  const auto& root = toyReference().generatedRoot;
  const auto bytes = readFile(root / "catalog-rank.json");
  const auto wire = std::string(bytes.begin(), bytes.end());
  const auto catalog = nativeParseJson(wire);
  NativeCanonicalSource source;
  source.modelBytes = readFile(root / catalog.at("source").at("file").get<std::string>());
  const auto parsed = NativeRequestCatalog::load(wire, std::move(source), assemblyControl());
  BOOST_REQUIRE(parsed.planningCache);
  BOOST_REQUIRE_EQUAL(parsed.planningCache->candidates.size(), 1);
  const auto& prepared = parsed.planningCache->candidates.front();
  const auto& plan = prepared.candidate.executionPlan;
  const auto& rankSource = catalog.at("rank_source");
  const auto stages = catalog.at("splitter").at("roles").size();
  BOOST_CHECK_EQUAL(plan.plannerKind, deepseek::NATIVE_DEEPSEEK_RANK_PLANNER);
  BOOST_REQUIRE_EQUAL(plan.stageLayout.size(), stages);
  BOOST_REQUIRE_EQUAL(prepared.roles.size(), 2 * stages);
  BOOST_CHECK_EQUAL(prepared.candidate.resultEgressRole,
                    plan.stageLayout.back().unitRoleIds.front());
  BOOST_CHECK_EQUAL(std::count_if(plan.steps.begin(), plan.steps.end(), [](const auto& step) {
    return step.operation == "SUM";
  }), rankSource.at("parallel_phases").size());
  std::set<std::string> artifacts, recipes;
  std::set<std::uint64_t> owned;
  const auto layerCut = catalog.at("splitter").value("layer_cut", std::uint64_t{8});
  const auto generationBytes = readFile(root / "generation-options.json");
  const auto generation = nativeParseJson({generationBytes.begin(), generationBytes.end()});
  const auto profileBytes = readFile(root / "local-profile-rank.json");
  const auto providers = nativeParseJson({profileBytes.begin(), profileBytes.end()}).at("providers");
  BOOST_REQUIRE_EQUAL(providers.size(), prepared.roles.size());
  NativeSelectionProjectionV3 projection;
  projection.plan = plan;
  projection.generationContract.enabled = true;
  projection.generationContract.stateInputNames =
    generation.at("stateInputNames").get<std::vector<std::string>>();
  projection.generationContract.stateOutputNames =
    generation.at("stateOutputNames").get<std::vector<std::string>>();
  projection.generationContract.stateSuccessorMap = generation.at("stateSuccessorMap");
  const auto preparedState = deepseek::deepSeekV41PreparedStateContract(prepared.candidate,
                                                                       prepared.roles);
  BOOST_CHECK(preparedState.stateInputNames == projection.generationContract.stateInputNames);
  BOOST_CHECK(preparedState.stateOutputNames == projection.generationContract.stateOutputNames);
  BOOST_CHECK_EQUAL(plan.stateInitialValues.size(), preparedState.stateInputNames.size());
  for (std::size_t i = 0; i < prepared.roles.size(); ++i) {
    const auto& role = prepared.roles.at(i);
    const auto stage = i / 2;
    const auto rank = i % 2;
    BOOST_CHECK_EQUAL(role.selectedRole, plan.stageLayout.at(stage).unitRoleIds.at(rank));
    BOOST_CHECK_EQUAL(role.selectedRole, providers.at(i).at("roles").at(0).get<std::string>());
    BOOST_CHECK_EQUAL(role.tensorParallelDegree, 2);
    BOOST_CHECK_EQUAL(role.tensorParallelRank, rank);
    BOOST_CHECK_EQUAL(role.layerBegin, stage == 0 ? 0 : layerCut);
    BOOST_CHECK_EQUAL(role.layerEnd, stage == 0 ? layerCut : 8);
    BOOST_CHECK(artifacts.insert(role.artifactDigest).second);
    BOOST_CHECK(recipes.insert(role.recipeDigest).second);
    const auto& inputs = parsed.stateMapping.inputs.at(role.selectedRole);
    const auto& outputs = parsed.stateMapping.outputs.at(role.selectedRole);
    BOOST_CHECK_EQUAL(inputs.size(), outputs.size());
    BOOST_CHECK_EQUAL(inputs.empty(), rank != 0);
    for (const auto node : role.nodeIndices) BOOST_CHECK(owned.insert(node).second);
    projection.assembly = role;
    projection.dataflow.terminalResponseOwner =
      role.selectedRole == prepared.candidate.resultEgressRole;
    const auto entries = nativeCanonicalOnnxEntryContracts(projection);
    BOOST_REQUIRE(!entries.empty());
    std::size_t successors = 0;
    for (const auto& [step, entry] : entries) {
      (void)step;
      successors += entry.stateSuccessorByInputGraphName.size();
    }
    BOOST_CHECK_EQUAL(successors, inputs.size());
    BOOST_CHECK_EQUAL(deepseek::deepSeekV41RunnerStateMetadata(projection).empty(), rank != 0);
    if (rank == 0) continue;
    auto broken = projection;
    for (auto& edge : broken.plan.dependencies) {
      if (edge.consumers == std::vector<std::string>{role.selectedRole} &&
          edge.operationKind == "ACTIVATION")
        edge.operationKind = "PIPELINE_TRANSFER";
    }
    BOOST_CHECK_THROW(nativeCanonicalOnnxEntryContracts(broken), std::invalid_argument);
    BOOST_CHECK_THROW(deepseek::deepSeekV41RunnerStateMetadata(broken), std::invalid_argument);
    broken = projection;
    broken.dataflow.terminalResponseOwner = true;
    BOOST_CHECK_THROW(nativeCanonicalOnnxEntryContracts(broken), std::invalid_argument);
  }
  BOOST_CHECK_EQUAL(owned.size() + rankSource.at("parallel_phases").size(),
                    rankSource.at("node_count").get<std::size_t>());

  const auto coldSource = parsed.preparation->sourceRefFor(parsed.model.descriptor);
  BOOST_REQUIRE(coldSource && coldSource->materialManifest);
  BOOST_REQUIRE(!coldSource->preparedMetadataJson.empty());
  NativeCanonicalSource reference;
  reference.preparedMetadataJson = coldSource->preparedMetadataJson;
  const auto manifest = coldSource->materialManifest->canonicalJson();
  reference.materialManifest = parseNativeCanonicalMaterialManifest({manifest.begin(),
                                                                      manifest.end()});
  BOOST_REQUIRE(reference.materialManifest && !reference.materialManifest->payloadsComplete);
  const auto reopened = NativeRequestCatalog::load(wire, std::move(reference), assemblyControl());
  BOOST_REQUIRE(reopened.planningCache);
  BOOST_REQUIRE_EQUAL(reopened.planningCache->candidates.size(), 1);
  const auto& restored = reopened.planningCache->candidates.front();
  BOOST_CHECK_EQUAL(restored.candidate.candidateDigest, prepared.candidate.candidateDigest);
  BOOST_REQUIRE_EQUAL(restored.roles.size(), prepared.roles.size());
  for (std::size_t i = 0; i < prepared.roles.size(); ++i) {
    BOOST_CHECK_EQUAL(restored.roles.at(i).selectedRole, prepared.roles.at(i).selectedRole);
    BOOST_CHECK_EQUAL(restored.roles.at(i).recipeDigest, prepared.roles.at(i).recipeDigest);
  }
}

BOOST_AUTO_TEST_CASE(CompilesThePhysicalToyIntoTypedRankCallsAndReductions)
{
  const auto& root = toyReference().generatedRoot;
  const auto loadNativeJson = [&](const char* filename) {
    const auto bytes = readFile(root / filename);
    return nativeParseJson(std::string(bytes.begin(), bytes.end()));
  };
  const auto rankSource = loadNativeJson("catalog-files.json").at("source");
  BOOST_REQUIRE_EQUAL(rankSource.at("parallel_layout").get<std::string>(), "tp-ep");
  const auto catalog = loadNativeJson("catalog-pp.json");
  const auto facts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(catalog.at("deepseek_v41")));
  const auto mapping = catalog.at("node_mapping").get<NativeCanonicalRolePreparer::NodeMap>();
  NativeCanonicalSource canonical;
  canonical.modelBytes = readFile(root / "deepseek_v41_toy_source_t03.onnx");
  const auto descriptor = fixture::completeModel(
    {MODEL_NAME, digestOf("physical-rank-toy"), digestOf("physical-rank-semantics"),
     rankSource.at("canonical_graph_digest").get<std::string>(), "onnx", "fp32",
     "deepseek-v41", "1"});
  const auto assembly = assemblyControl();
  auto inspection = inspectNativeOnnxSourceGraph(canonical, descriptor, assembly);
  deepseek::recordDeepSeekV41RankNodeFacts(inspection, canonical.modelBytes, assembly);
  const auto sourceDigest = nativePlanningDigest(canonical.modelBytes.data(),
                                                  canonical.modelBytes.size());
  const auto generation = loadNativeJson("generation-options.json");
  const auto successorMap = generation.at("stateSuccessorMap").get<std::string>();
  const NativeRequestControl control{"/fixture/deepseek-rank", 1, assembly.deadline, [] {
    return false;
  }};
  using StageEnds = std::vector<std::pair<std::string, std::uint64_t>>;
  const StageEnds twoStages{{ROLE0, 4}, {ROLE1, 8}};
  const auto compile = [&](const NativeJson& layout, const StageEnds& stages,
                           const std::string& states) {
    return deepseek::nativeCompileDeepSeekV41RankPlan(sourceDigest, inspection,
      facts, mapping, layout, stages, states, "/fixture/rank-generation", control);
  };
  const auto plan = compile(rankSource, twoStages, successorMap);
  BOOST_REQUIRE_EQUAL(plan.roles.size(), 4);
  BOOST_REQUIRE_EQUAL(plan.stageLayout.size(), 2);
  for (const auto& stage : plan.stageLayout) BOOST_CHECK_EQUAL(stage.degree(), 2);
  std::set<std::uint64_t> callNodes;
  std::set<std::string> stateOwners;
  std::map<std::string, const NativeExecutionStepSpec*> sums;
  std::map<std::string, const NativeExecutionStepSpec*> byStep;
  for (const auto& step : plan.steps) {
    byStep.emplace(step.stepId, &step);
    if (step.operation == "SUM") {
      BOOST_REQUIRE_EQUAL(step.outputSlots.size(), 1);
      BOOST_CHECK(step.onnxNodeIndices.empty());
      BOOST_CHECK(step.artifactEntry.empty());
      BOOST_CHECK(sums.emplace(step.outputSlots.front().slotId, &step).second);
      continue;
    }
    for (const auto node : step.onnxNodeIndices) BOOST_CHECK(callNodes.insert(node).second);
    for (const auto& state : step.localStateSlots) BOOST_CHECK(stateOwners.insert(state).second);
  }
  BOOST_CHECK_EQUAL(callNodes.size() + sums.size(), inspection.graph.nodes.size());
  BOOST_CHECK_EQUAL(stateOwners.size(), parseNativeStateSuccessorMap(successorMap).size());
  const auto& phases = rankSource.at("parallel_phases");
  BOOST_REQUIRE_EQUAL(sums.size(), phases.size());
  for (const auto& phase : phases) {
    const auto sum = sums.at(phase.at("output").get<std::string>());
    BOOST_REQUIRE_EQUAL(sum->inputSlots.size(), 2);
    const auto layer = phase.at("layer").get<std::uint64_t>();
    const auto& stage = plan.stageLayout.at(layer < 4 ? 0 : 1);
    BOOST_CHECK_EQUAL(sum->unitId, stage.unitRoleIds.front());
    for (std::size_t rank = 0; rank < 2; ++rank) {
      const auto& input = sum->inputSlots.at(rank);
      const auto source = byStep.at(input.producerStepId);
      const auto& recorded = phase.at("ranks").at(rank);
      BOOST_CHECK_EQUAL(source->unitId, stage.unitRoleIds.at(rank));
      BOOST_CHECK_EQUAL(input.producerSlotId, recorded.at("partial").get<std::string>());
      BOOST_CHECK(source->onnxNodeIndices ==
                  recorded.at("node_indices").get<std::vector<std::uint64_t>>());
      BOOST_CHECK_EQUAL(input.source, rank == 0 ? "LOCAL_STEP" : "REMOTE_STEP");
      BOOST_CHECK_EQUAL(input.layoutDigest, sum->outputSlots.front().layoutDigest);
    }
  }
  BOOST_CHECK(std::any_of(plan.dependencies.begin(), plan.dependencies.end(), [&] (const auto& e) {
    return e.producers.front() == plan.stageLayout.at(0).unitRoleIds.front() &&
           e.consumers.front() == plan.stageLayout.at(1).unitRoleIds.front() &&
           e.producerSlotId == "role1.epoch_input.h" && e.useNdnsfDataV1;
  }));
  for (const auto& stage : plan.stageLayout) {
    const auto& main = stage.unitRoleIds.front();
    const auto& peer = stage.unitRoleIds.back();
    std::size_t earlyInputs = 0;
    std::size_t stepInputs = 0;
    const auto firstPeerCall = std::find_if(plan.steps.begin(), plan.steps.end(),
      [&](const auto& step) { return step.unitId == peer; });
    BOOST_REQUIRE(firstPeerCall != plan.steps.end());
    for (const auto& dependency : plan.dependencies) {
      if (dependency.producers.front() == peer && dependency.consumers.front() == main)
        BOOST_CHECK_NE(dependency.operationKind, "ACTIVATION");
      if (dependency.producers.front() != main || dependency.consumers.front() != peer) continue;
      if (dependency.operationKind == "ACTIVATION") {
        ++earlyInputs;
        BOOST_CHECK_EQUAL(dependency.consumerStepId, firstPeerCall->stepId);
      }
      else if (dependency.operationKind == "PIPELINE_TRANSFER") {
        ++stepInputs;
      }
    }
    BOOST_CHECK_EQUAL(earlyInputs, 1U);
    BOOST_CHECK_GT(stepInputs, 1U);
  }
  const auto oneStage = compile(rankSource, {{FULL_ROLE, 8}}, successorMap);
  BOOST_CHECK_EQUAL(oneStage.roles.size(), 2);
  BOOST_CHECK_EQUAL(oneStage.steps.size(), plan.steps.size() - 1);

  auto wrong = rankSource;
  auto& first = wrong.at("parallel_phases").at(0);
  first.at("ranks").at(1).at("node_indices") = first.at("ranks").at(0).at("node_indices");
  BOOST_CHECK_THROW(compile(wrong, twoStages, successorMap), std::invalid_argument);
  wrong = rankSource;
  wrong.at("parallel_phases").at(0).at("ranks").at(1).at("inputs").erase(0);
  BOOST_CHECK_THROW(compile(wrong, twoStages, successorMap), std::invalid_argument);
  BOOST_CHECK_THROW(compile(rankSource, twoStages, successorMap.substr(successorMap.find(',') + 1)),
                    std::invalid_argument);
  const auto graphMetadata = inspection.graphMetadataJson;
  auto missingFacts = nativeParseJson(graphMetadata);
  missingFacts.erase("plainRankOpOrdinals");
  inspection.graphMetadataJson = nativeCanonicalJson(missingFacts);
  BOOST_CHECK_EXCEPTION(compile(rankSource, twoStages, successorMap), std::invalid_argument,
    [](const auto& error) {
      return std::string_view(error.what()).find("lacks prepared operator facts") !=
        std::string_view::npos;
    });
  inspection.graphMetadataJson = graphMetadata;

  // Exercise the provider's canonical extraction for the built plan, including
  // its real state-bearing CALLs and its dependency inputs from virtual SUMs.
  NativeSelectionProjectionV3 projection;
  projection.plan = plan;
  auto& role = projection.assembly;
  role.selectedRole = plan.stageLayout.front().unitRoleIds.front();
  role.tensorParallelDegree = 2;
  role.maxNodes = inspection.graph.nodes.size();
  std::set<std::uint64_t> owned;
  std::size_t calls = 0;
  for (const auto& step : plan.steps) {
    if (step.unitId != role.selectedRole || step.operation != "CALL_SUBGRAPH") continue;
    owned.insert(step.onnxNodeIndices.begin(), step.onnxNodeIndices.end());
    ++calls;
  }
  role.nodeIndices.assign(owned.begin(), owned.end());
  const auto frontier = inspectNativeSourceBoundary(inspection.graph,
    nativeParseJson(inspection.graphMetadataJson), owned, {}, assembly.requireActive);
  for (const auto& [name, port] : frontier.inputs) role.expectedInputs.push_back(port);
  for (const auto& [name, port] : frontier.outputs) role.expectedOutputs.push_back(port);
  projection.generationContract.enabled = true;
  projection.generationContract.stateSuccessorMap = successorMap;
  projection.generationContract.stateInputNames =
    generation.at("stateInputNames").get<std::vector<std::string>>();
  projection.generationContract.stateOutputNames =
    generation.at("stateOutputNames").get<std::vector<std::string>>();
  const auto producer = deriveNativeCanonicalMaterialManifest(canonical, assembly);
  const auto manifest = producer->canonicalJson();
  NativeCanonicalSource selected;
  selected.materialManifest =
    parseNativeCanonicalMaterialManifest({manifest.begin(), manifest.end()});
  const auto closure = selectNativeCanonicalMaterialPayloads(*selected.materialManifest,
    role.nodeIndices, {}, assembly.requireActive);
  for (const auto& payload : producer->payloads) {
    if (closure.count(payload.payloadId) != 0) selected.materialPayloads.push_back(payload);
  }
  const auto roleBytes = materializeNativeCanonicalModel(selected, role.nodeIndices,
    role.expectedInputs, role.expectedOutputs, assembly);
  std::size_t verifiedEntries = 0;
  std::size_t verifiedStateEntries = 0;
  extractNativeOnnxEntryGraphs(projection, roleBytes, 0, assembly,
    [&](const auto& call, const auto& bytes) {
      onnx::ModelProto entry;
      BOOST_REQUIRE(entry.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())));
      BOOST_CHECK_EQUAL(entry.graph().node_size(), call.onnxNodeIndices.size());
      BOOST_CHECK_EQUAL(entry.graph().input_size(),
                        call.inputSlots.size() + call.localStateSlots.size());
      BOOST_CHECK_EQUAL(entry.graph().output_size(),
                        call.outputSlots.size() + call.localStateSlots.size());
      ++verifiedEntries;
      if (!call.localStateSlots.empty()) ++verifiedStateEntries;
    });
  BOOST_CHECK_EQUAL(verifiedEntries, calls);
  BOOST_CHECK_GT(verifiedStateEntries, 1U);
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace
} // namespace ndnsf::di

