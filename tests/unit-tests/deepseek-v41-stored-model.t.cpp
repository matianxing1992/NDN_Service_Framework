// Spec272 T02 batch 4 (C6): DeepSeek-V4.1 source-free stored-model round trip.
//
// The cases cover the audit P1-1 gap end to end with the real generated toy
// artifacts and the production catalog/publication/reopen path:
//   * the source-backed DEEPSEEK_V41 catalog is published once through
//     nativePublishStoredPreparedModel and reopened by name from a *fresh*,
//     disk-backed Repo instance (no in-process packet map), then again from a
//     child process; candidate canonical JSON, role recipe digests, graph
//     digest, V2 step template and source digests must be byte-identical to the
//     source-side preparation;
//   * every original stored packet is fetched by its recorded Name from a
//     fresh instance and compared byte for byte with the published wire, and
//     every logical object is read back through the production read API;
//   * negative cases: a packet whose content changes under the same Name is
//     rejected, a tampered index digest is rejected, a stored catalog without
//     the deepseek_v41 facts section is rejected, and a stored catalog that
//     disables a layer or a state slot is rejected instead of being completed
//     from the residual graph/material objects.
//
// The fixture helpers are adapted from tests/unit-tests/deepseek-v41-execution.t.cpp:
// the real two-role export is merged into one original graph, the facts and
// node ownership are derived from it, and the catalog configuration is built
// against the inspected source identity.

#include "tests/boost-test.hpp"
#include "tests/fixtures/test-resource-paths.hpp"
#include "tests/fixtures/spec182/native-model-fixture.hpp"

#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-catalog.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/deepseek/deepseek-v41-facts.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxRecipeAssembler.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestCatalog.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-step-template-json.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-multi-publication.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-preparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/stored-model-repository.hpp"
#include "tests/unit-tests/generic-dynamic-api-fixture.hpp"

#include <onnx/onnx_pb.h>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace ndnsf::di {
namespace {

using Bytes = std::vector<std::uint8_t>;
using deepseek::DeepSeekV41Facts;

constexpr const char* MODEL_NAME = "deepseek-v41-toy";
constexpr const char* MODEL_REVISION = "1bae0e1088993b9b82de08f59de5be5a34e42170";
constexpr const char* ROLE0 = "/deepseek/toy/stage/0";
constexpr const char* ROLE1 = "/deepseek/toy/stage/1";
constexpr const char* REFERENCE_SCHEMA = "ndnsf.spec272.deepseek_v41_toy.cpp_reference/1";
constexpr const char* SHARED_TOKEN = "input_ids";
constexpr const char* RENAMED_H = "role1.epoch_input.h";
constexpr const char* RENAMED_PRE_MIX = "role1.epoch_input.pre_mix";
constexpr const char* PRODUCER = "/fixture/spec272-deepseek";
constexpr const char* REPOSITORY = "/fixture/spec272-deepseek-repo";
constexpr const char* CHILD_DIR_ENV = "SPEC272_STORED_MODEL_CHILD_DIR";
constexpr const char* CHILD_FINGERPRINT = "child-fingerprint.json";
constexpr const char* CHILD_COUNTS = "child-counts.json";

Bytes
bytesOf(const std::string& text)
{
  return Bytes(text.begin(), text.end());
}

[[noreturn]] void
fail(const std::string& message)
{
  throw std::runtime_error("spec272 deepseek stored model: " + message);
}

std::string
digestOf(const std::string& value)
{
  return nativePlanningDigest(value);
}

std::string
digestOf(const Bytes& value)
{
  return nativePlanningDigest(value.data(), value.size());
}

Bytes
readFile(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input) fail("cannot open fixture file: " + path.string());
  std::vector<char> bytes((std::istreambuf_iterator<char>(input)),
                          std::istreambuf_iterator<char>());
  return Bytes(bytes.begin(), bytes.end());
}

void
writeFile(const std::filesystem::path& path, const Bytes& bytes, bool privateFile = false)
{
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output) fail("cannot write " + path.string());
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  if (!output.good()) fail("cannot write " + path.string());
  output.close();
  if (privateFile && ::chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0)
    fail("cannot restrict " + path.string());
}

std::vector<std::int64_t>
int64Array(const boost::property_tree::ptree& node)
{
  std::vector<std::int64_t> values;
  for (const auto& item : node)
    values.push_back(item.second.get_value<std::int64_t>());
  return values;
}

// ---------------------------------------------------------------- reference

/** Persistent state tensor of one exported artifact, read from the frozen C++
 * reference index. Only the state table is needed: these cases exercise the
 * stored-model lifecycle, not numerical execution. */
struct StateRef
{
  std::string input;
  std::string output;
  std::string dtype;
  std::vector<std::int64_t> shape;
};

struct ArtifactRef
{
  std::string file;
  std::vector<StateRef> states;
};

struct Reference
{
  std::filesystem::path fixtureRoot;
  std::filesystem::path generatedRoot;
  std::map<std::string, ArtifactRef> artifacts;

  static Reference
  load(const std::filesystem::path& fixtureRoot)
  {
    Reference reference;
    reference.fixtureRoot = fixtureRoot;
    reference.generatedRoot = fixtureRoot / "generated";
    const auto indexPath = reference.generatedRoot / "cpp_reference" / "index.json";
    if (!std::filesystem::is_regular_file(indexPath))
      fail("missing " + indexPath.string() +
           "; run tests/fixtures/spec272/check_fixture.py --no-rebuild first");
    boost::property_tree::ptree root;
    try {
      boost::property_tree::read_json(indexPath.string(), root);
    }
    catch (const std::exception& error) {
      fail("cannot parse " + indexPath.string() + ": " + error.what());
    }
    if (root.get<std::string>("schema", "") != REFERENCE_SCHEMA)
      fail("unexpected C++ reference schema");
    for (const auto& item : root.get_child("artifacts")) {
      ArtifactRef artifact;
      artifact.file = item.second.get<std::string>("file");
      for (const auto& slot : item.second.get_child("state_slots")) {
        StateRef state;
        state.input = slot.second.get<std::string>("input");
        state.output = slot.second.get<std::string>("output");
        state.dtype = slot.second.get<std::string>("dtype");
        state.shape = int64Array(slot.second.get_child("shape"));
        artifact.states.push_back(std::move(state));
      }
      reference.artifacts.emplace(item.first, std::move(artifact));
    }
    for (const auto& artifact : reference.artifacts) {
      const auto modelPath = reference.generatedRoot / artifact.second.file;
      if (!std::filesystem::is_regular_file(modelPath))
        fail("missing generated ONNX artifact: " + modelPath.string());
    }
    return reference;
  }
};

const Reference&
toyReference()
{
  static const Reference reference = Reference::load(
    ndnsf::test::testFixturePath("spec272/README.md").parent_path());
  return reference;
}

// ------------------------------------------------------------ toy facts

/** Per-layer toy schedule, frozen by the generator and repeated by
 * generated/facts.json (layer_schedule). */
struct ToyLayer
{
  const char* attention;
  const char* compression;
  bool engram;
  int kvProducer;
  int candidateMaskProducer;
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
  const auto dot = name.find('.');
  return dot == std::string::npos ? name : name.substr(dot + 1);
}

std::string
semanticSlotName(const std::string& physicalName, const std::string& rolePrefix)
{
  std::string name = physicalName;
  if (name.rfind(rolePrefix + ".", 0) == 0) name = name.substr(rolePrefix.size() + 1);
  return name;
}

NativeJson mergedFactsJson(const Reference& reference);

/** Facts with the real merged graph's node ownership injected per layer. */
NativeJson
factsWithNodes(const Reference& reference, const std::vector<std::vector<std::string>>& nodes)
{
  auto facts = mergedFactsJson(reference);
  auto layers = facts.at("layers");
  for (std::size_t index = 0; index < nodes.size(); ++index)
    layers.at(index)["nodes"] = nodes.at(index);
  facts["layers"] = std::move(layers);
  return facts;
}

/** Model facts of the real two-role export, derived from the exported state
 * tables exactly as the production catalog route consumes them. */
NativeJson
mergedFactsJson(const Reference& reference)
{
  const auto schedule = toySchedule();
  NativeJson layers = NativeJson::array();
  for (std::size_t index = 0; index < schedule.size(); ++index) {
    const auto& layer = schedule.at(index);
    const auto artifactId = index < 4 ? std::string("role0") : std::string("role1");
    const auto& artifact = reference.artifacts.at(artifactId);
    NativeJson slots = NativeJson::array();
    for (const auto& state : artifact.states) {
      const auto semantic = semanticSlotName(state.input, artifactId);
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

// ------------------------------------------------------------ merged source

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
  if (name.find("engram_tail.next") != std::string::npos) return highestEngram;
  if (name.find("epoch_output.") != std::string::npos ||
      name.find("epoch_input.") != std::string::npos)
    return layerEnd - 1;
  if (name.size() >= 6 && name.compare(name.size() - 6, 6, "logits") == 0)
    return layerEnd - 1;
  fail("cannot derive the owning layer of graph output '" + name + "'");
}

struct RoleOwnership
{
  std::map<std::uint64_t, std::uint64_t> layerByOrdinal;
  std::vector<std::vector<std::uint64_t>> ordinalsByLayer;
};

/** Explicit semantic node ownership of one role artifact.
 *
 * The maintained exporter appends every state successor Identity at the graph
 * tail, so ordinal order alone cannot express layer ownership; the catalog
 * therefore consumes this explicit mapping. */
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
    const auto owner = outputOwnerLayer(node.output(0), layerBegin, layerEnd, highestEngram);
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
    result.layerByOrdinal.emplace(ordinal, owner);
  }
  for (const auto& [ordinal, owner] : outputOwner) {
    if (ordinal < firstTail) fail("tail output Identity is not at the graph tail");
    result.layerByOrdinal.emplace(ordinal, owner);
  }
  for (const auto& item : result.layerByOrdinal)
    result.ordinalsByLayer.at(static_cast<std::size_t>(item.second - layerBegin))
      .push_back(item.first);
  return result;
}

struct MergedToySource
{
  Bytes bytes;
  NativeJson nodeMapping = NativeJson::object();
  NativeJson facts;
};

/** Merge the two independently exported role artifacts into the one original
 * graph the production catalog describes (same merge as batch 3). */
MergedToySource
mergeToyArtifacts(const Reference& reference)
{
  onnx::ModelProto role0;
  onnx::ModelProto role1;
  const auto bytes0 = readFile(reference.generatedRoot / reference.artifacts.at("role0").file);
  const auto bytes1 = readFile(reference.generatedRoot / reference.artifacts.at("role1").file);
  if (!role0.ParseFromArray(bytes0.data(), static_cast<int>(bytes0.size())) ||
      !role1.ParseFromArray(bytes1.data(), static_cast<int>(bytes1.size())))
    fail("cannot parse the generated role artifacts");
  renameTensor(role0, "role0.input_ids", SHARED_TOKEN);
  renameTensor(role1, "role1.input_ids", SHARED_TOKEN);
  renameTensor(role0, "role0.epoch_output.h", RENAMED_H);
  renameTensor(role0, "role0.epoch_output.pre_mix", RENAMED_PRE_MIX);
  {
    std::set<std::string> role0Names;
    for (const auto& node : role0.graph().node())
      for (const auto& output : node.output())
        if (!output.empty()) role0Names.insert(output);
    for (const auto& input : role0.graph().input()) role0Names.insert(input.name());
    for (const auto& initializer : role0.graph().initializer())
      role0Names.insert(initializer.name());
    std::map<std::string, std::string> renames;
    for (const auto& node : role1.graph().node())
      for (const auto& output : node.output())
        if (!output.empty() && role0Names.count(output) != 0)
          renames.emplace(output, "r1/" + output);
    auto* graph1 = role1.mutable_graph();
    for (auto& node : *graph1->mutable_node()) {
      for (auto& input : *node.mutable_input())
        if (const auto found = renames.find(input); found != renames.end())
          input = found->second;
      for (auto& output : *node.mutable_output())
        if (const auto found = renames.find(output); found != renames.end())
          output = found->second;
    }
    for (auto& output : *graph1->mutable_output())
      if (const auto found = renames.find(output.name()); found != renames.end())
        output.set_name(found->second);
  }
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
  return {std::chrono::steady_clock::now() + std::chrono::minutes(20), [] {}, 64U << 20,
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
    const auto begin = artifact == "role0" ? 0U : 4U;
    const auto end = artifact == "role0" ? 4U : 8U;
    for (std::uint64_t layer = begin; layer < end; ++layer) {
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
                {"max_source_bytes", 256U << 20},
                {"max_assembled_bytes", 256U << 20},
                {"max_nodes", 8192}}},
    {"publication", {{"artifact_root", "/fixture/artifacts"},
                     {"material_bundle_policy", "prepared-role-v1"}}},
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

/** One immutable source-side preparation shared by every case. The catalog
 * keeps the inspected source alive exactly as the cold prepare would. */
struct SourceFixture
{
  MergedToySource merged;
  MergedCatalog catalog;
  NativeRequestCatalog cold;
  std::string configuration;
  std::string storedConfiguration;
};

const SourceFixture&
sourceFixture()
{
  static const SourceFixture fixture = [] {
    const auto& reference = toyReference();
    const auto control = assemblyControl();
    SourceFixture value;
    value.merged = mergeToyArtifacts(reference);
    value.catalog = makeMergedCatalog(reference, value.merged, control);
    value.configuration = nativeCanonicalJson(value.catalog.json);
    value.cold = loadMergedCatalog(value.catalog, control);
    value.storedConfiguration = nativeStoredModelConfigurationIdentity(value.configuration);
    return value;
  }();
  return fixture;
}

// ------------------------------------------------------------ scratch + repo

class ScratchRoot
{
public:
  ScratchRoot()
  {
    auto templ = ndnsf::test::makeTestScratchTemplate("ndnsf-spec272-stored-model");
    std::vector<char> buffer(templ.begin(), templ.end());
    buffer.push_back('\0');
    const char* created = ::mkdtemp(buffer.data());
    if (created == nullptr) fail("cannot create the scratch directory");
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

/** A disk-backed stand-in for Repo's original-packet store.
 *
 * Every committed packet becomes one file keyed by the hash of its canonical
 * Data Name; fetch reads that file from disk. A fresh instance therefore has no
 * in-process packet map: it can only serve a name that was actually persisted,
 * which is the property a Repo restart exposes. */
class DiskRepository
{
public:
  explicit DiskRepository(std::filesystem::path root)
    : m_root(std::move(root))
  {
    std::error_code error;
    std::filesystem::create_directories(m_root, error);
    if (error) fail("cannot create the disk repository: " + error.message());
  }

  NativeStoredModelPacketIo io()
  {
    NativeStoredModelPacketIo port;
    port.requireCurrent = [] {};
    port.commit = [this] (NativeStoredModelPacketIo::PacketWires wires,
                          const std::string& expectedDigest) {
      Bytes joined;
      for (const auto& wire : wires) joined.insert(joined.end(), wire.begin(), wire.end());
      if (digestOf(joined) != expectedDigest) fail("committed group digest differs");
      for (auto& wire : wires) {
        const ndn::Data packet{ndn::Block(ndn::span<const std::uint8_t>(wire.data(),
                                                                        wire.size()))};
        const auto name = canonicalName(packet.getName());
        const auto path = pathFor(packet.getName());
        if (std::filesystem::is_regular_file(path)) {
          if (readFile(path) != wire)
            throw std::runtime_error("immutable packet conflict for " + name);
        }
        else {
          writeFile(path, wire);
        }
        m_publishedWireDigests[name] = digestOf(wire);
      }
    };
    port.fetch = [this] (const std::vector<ndn::Name>& names) {
      NativeStoredModelPacketIo::PacketWires result;
      for (const auto& name : names) {
        const auto path = pathFor(name);
        if (!std::filesystem::is_regular_file(path))
          throw std::runtime_error("disk repository packet is missing: " + path.string());
        auto wire = readFile(path);
        m_fetchedWireDigests[canonicalName(name)] = digestOf(wire);
        result.push_back(std::move(wire));
      }
      return result;
    };
    port.requireCommitted = [this] (const ndn::Name& first, const std::string& digest,
                                    std::uint64_t bytes) {
      auto name = first;
      Bytes joined;
      while (joined.size() < bytes) {
        const auto wire = readFile(pathFor(name));
        if (wire.empty() || wire.size() > bytes - joined.size())
          fail("committed group size differs");
        joined.insert(joined.end(), wire.begin(), wire.end());
        if (joined.size() < bytes)
          name = ndn::Name(name.getPrefix(-1)).appendSegment(name[-1].toSegment() + 1);
      }
      if (digestOf(joined) != digest)
        fail("recovered group digest differs");
    };
    return port;
  }

  /** Test-owned tamper hook: overwrite one already committed packet in place,
   * keeping its Name. */
  void overwrite(const ndn::Name& name, const Bytes& wire)
  {
    writeFile(pathFor(name), wire);
  }

  std::uint64_t committedPackets() const { return m_publishedWireDigests.size(); }
  std::uint64_t fetchedPackets() const { return m_fetchedWireDigests.size(); }
  const std::map<std::string, std::string>& publishedWireDigests() const
  {
    return m_publishedWireDigests;
  }

private:
  static std::string
  canonicalName(const ndn::Name& name)
  {
    return name.toUri(ndn::name::UriFormat::CANONICAL);
  }

  std::filesystem::path
  pathFor(const ndn::Name& name) const
  {
    const auto digest = digestOf(canonicalName(name));
    return m_root / digest.substr(7);
  }

  std::filesystem::path m_root;
  std::map<std::string, std::string> m_publishedWireDigests;
  std::map<std::string, std::string> m_fetchedWireDigests;
};

// ------------------------------------------------------------ publication

NativeStoredModelPublication
publishStoredModel(ndn::KeyChain& keys, DiskRepository& repository,
                   const NativeRequestCatalog& catalog, const std::string& configuration)
{
  const ndn::Name producer(PRODUCER);
  auto io = repository.io();
  return nativePublishStoredPreparedModel(keys, producer, ndn::Name(REPOSITORY),
    ndn::Name(producer).append("models").appendVersion(1), catalog, configuration, io);
}

/** Read every logical object of one publication through the production read API. */
std::map<std::string, Bytes>
readAllObjects(const NativeStoredModelHandle& handle, const NativeStoredModelCatalog& objects,
               const NativeStoredModelPacketIo& io)
{
  std::map<std::string, Bytes> plaintext;
  for (const auto& item : objects.objects())
    plaintext.emplace(item.first,
      nativeReadStoredModelObject(handle, objects, item.first, io));
  return plaintext;
}

/** Rebuild one stored publication whose catalog object carries another
 * source-free configuration while every residual material/metadata object is
 * reused byte for byte from the original publication. */
NativeStoredModelPublication
republishWithCatalogConfiguration(ndn::KeyChain& keys,
                                  const std::filesystem::path& repositoryRoot,
                                  const std::string& modelDigest,
                                  const std::map<std::string, Bytes>& plaintext,
                                  const std::string& configuration,
                                  const ndn::Name& prefix)
{
  const auto storedConfiguration = nativeStoredModelConfigurationIdentity(configuration);
  const auto catalogId = "catalog-" + nativePlanningDigest(storedConfiguration).substr(7);
  std::vector<NativeStoredModelInput> inputs;
  for (const auto& item : plaintext) {
    if (item.first.compare(0, 8, "catalog-") == 0) continue;
    inputs.push_back({item.first, item.second});
  }
  inputs.push_back({catalogId, Bytes(storedConfiguration.begin(), storedConfiguration.end())});
  DiskRepository repository(repositoryRoot);
  auto io = repository.io();
  std::size_t next = 0;
  return nativePublishStoredModel(keys, ndn::Name(PRODUCER), ndn::Name(REPOSITORY),
    prefix, modelDigest, catalogId, "business-root",
    [&] () -> std::optional<NativeStoredModelInput> {
      if (next == inputs.size()) return std::nullopt;
      return inputs[next++];
    }, io);
}

// ------------------------------------------------------------ fingerprint

/** Everything a reopened catalog must reproduce from the source side. */
struct CatalogFingerprint
{
  std::string modelDigest;
  std::string candidateDigest;
  std::string candidateJson;
  std::string graphDigest;
  std::string planJson;
  std::string dependenciesJson;
  std::string validatedPlanJson;
  std::vector<std::string> roles;
  std::vector<std::string> recipeDigests;
  std::vector<std::vector<std::uint64_t>> roleNodes;
  std::string sourceDigest;
  std::string canonicalGraphDigest;
  std::string canonicalInitializerDigest;
  std::uint64_t canonicalSourceBytes = 0;
  std::string configurationDigest;
};

CatalogFingerprint
fingerprint(const NativeRequestCatalog& catalog, const std::string& configuration)
{
  CatalogFingerprint result;
  result.modelDigest = catalog.model.descriptor.modelDigest();
  if (!catalog.planningCache || catalog.planningCache->candidates.size() != 1)
    fail("catalog did not seal exactly one prepared candidate");
  const auto& prepared = catalog.planningCache->candidates.front();
  result.candidateDigest = prepared.candidate.candidateDigest;
  result.candidateJson = prepared.candidate.canonicalJson();
  result.graphDigest = prepared.candidate.graphDigest;
  result.planJson = nativeCanonicalJson(nativeV2StepTemplateJson(prepared.candidate.executionPlan));
  result.dependenciesJson = nativeCanonicalJson(
    nativeDependenciesJson(prepared.candidate.executionPlan.dependencies));
  for (const auto& role : prepared.roles) {
    result.roles.push_back(role.selectedRole);
    result.recipeDigests.push_back(role.recipeDigest);
    result.roleNodes.push_back(role.nodeIndices);
  }
  const auto model = catalog.preparation->modelRefFor(catalog.model.descriptor);
  const auto templatePlan = catalog.planningCache->validatedTemplate(
    *model, catalog.cooperativeSplitter.get());
  if (!templatePlan) fail("catalog has no validated plan template");
  result.validatedPlanJson = nativeCanonicalJson(
    nativeV2StepTemplateJson(templatePlan->execution(0)));
  result.sourceDigest = catalog.model.canonicalSourceDigest;
  result.canonicalGraphDigest = catalog.model.canonicalGraphDigest;
  result.canonicalInitializerDigest = catalog.model.canonicalInitializerDigest;
  result.canonicalSourceBytes = catalog.model.canonicalSourceBytes;
  result.configurationDigest = digestOf(configuration);
  return result;
}

/** Canonical JSON of the fingerprint, used as the fresh-process comparison wire. */
std::string
fingerprintJson(const CatalogFingerprint& value)
{
  return nativeCanonicalJson(NativeJson{
    {"modelDigest", value.modelDigest},
    {"candidateDigest", value.candidateDigest},
    {"candidateJson", value.candidateJson},
    {"graphDigest", value.graphDigest},
    {"planJson", value.planJson},
    {"dependenciesJson", value.dependenciesJson},
    {"validatedPlanJson", value.validatedPlanJson},
    {"roles", value.roles},
    {"recipeDigests", value.recipeDigests},
    {"sourceDigest", value.sourceDigest},
    {"canonicalGraphDigest", value.canonicalGraphDigest},
    {"canonicalInitializerDigest", value.canonicalInitializerDigest},
    {"canonicalSourceBytes", value.canonicalSourceBytes},
    {"configurationDigest", value.configurationDigest}});
}

void
checkFingerprintEqual(const CatalogFingerprint& expected, const CatalogFingerprint& actual,
                      const std::string& where)
{
  BOOST_TEST_MESSAGE("spec272 stored-model fingerprint: " << where << " candidate="
                     << actual.candidateDigest << " graph=" << actual.graphDigest);
  BOOST_CHECK(actual.modelDigest == expected.modelDigest);
  BOOST_CHECK(actual.candidateDigest == expected.candidateDigest);
  BOOST_CHECK(actual.candidateJson == expected.candidateJson);
  BOOST_CHECK(actual.graphDigest == expected.graphDigest);
  BOOST_CHECK(actual.planJson == expected.planJson);
  BOOST_CHECK(actual.dependenciesJson == expected.dependenciesJson);
  BOOST_CHECK(actual.validatedPlanJson == expected.validatedPlanJson);
  BOOST_CHECK(actual.roleNodes == expected.roleNodes);
  BOOST_CHECK(actual.sourceDigest == expected.sourceDigest);
  BOOST_CHECK(actual.canonicalGraphDigest == expected.canonicalGraphDigest);
  BOOST_CHECK(actual.canonicalInitializerDigest == expected.canonicalInitializerDigest);
  BOOST_CHECK_EQUAL(actual.canonicalSourceBytes, expected.canonicalSourceBytes);
  BOOST_CHECK(actual.configurationDigest == expected.configurationDigest);
  BOOST_REQUIRE_EQUAL(actual.roles.size(), expected.roles.size());
  BOOST_REQUIRE_EQUAL(actual.recipeDigests.size(), expected.recipeDigests.size());
  for (std::size_t index = 0; index < expected.roles.size(); ++index) {
    BOOST_CHECK(actual.roles[index] == expected.roles[index]);
    BOOST_CHECK(actual.recipeDigests[index] == expected.recipeDigests[index]);
  }
}

} // namespace

BOOST_AUTO_TEST_SUITE(Spec272DeepSeekStoredModel)

BOOST_AUTO_TEST_CASE(CanonicalMultipartPublicationResumesAndReopensWithoutSource)
{
  const auto& fixture = sourceFixture();
  auto catalogInput = fixture.catalog;
  catalogInput.json["publication"]["stored_part_material_bytes"] = 2U << 20;
  const auto control = assemblyControl();
  const auto configuration = nativeCanonicalJson(catalogInput.json);
  const auto loadedCatalog = loadMergedCatalog(catalogInput, control);
  ScratchRoot scratch;
  const auto journal = scratch.path() / "preparation";
  const auto handlePath = scratch.path() / "sealed-handle";
  const auto ring = scratch.path() / "keys";
  writeFile(ring, bytesOf("fixture-key " + std::string(64, '5') + "\n"), true);
  ndn_service_framework::test::ScopedEnvironmentValue keyRing("NDNSF_FILE_KEYRING",
                                                               ring.c_str());
  const auto key = nativeFileProtectionKeyFromEnvironment();
  BOOST_REQUIRE(key);
  const NativeStoredModelHandleOutput output{handlePath, *key};
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publish = [&](const NativeStoredModelPacketIo& io,
                           const std::function<NativeRequestCatalog()>& load) {
    return nativePublishStoredPreparedModel(keys, ndn::Name(PRODUCER), ndn::Name(REPOSITORY), {},
      load, configuration, io, journal, false, &output);
  };
  std::size_t sourceLoads = 0;
  const auto source = [&] {
    ++sourceLoads;
    return loadedCatalog;
  };

  DiskRepository first(scratch.path() / "repo");
  auto firstIo = first.io();
  auto commit = firstIo.commit;
  ndn::Name firstRoot;
  firstIo.commit = [&](auto wires, const auto& digest) {
    if (!firstRoot.empty())
      throw std::runtime_error("fixture interruption after the first weight root");
    const ndn::Data packet{ndn::Block(ndn::span<const std::uint8_t>(wires.front()))};
    commit(std::move(wires), digest);
    if (packet.getName()[-1] == ndn::name::Component("root"))
      firstRoot = packet.getName();
  };
  BOOST_CHECK_EXCEPTION(publish(firstIo, source), std::runtime_error,
    [](const auto& error) {
      return std::string(error.what()) == "fixture interruption after the first weight root";
    });
  BOOST_REQUIRE(!firstRoot.empty());
  BOOST_CHECK(!std::filesystem::exists(handlePath));

  DiskRepository restarted(scratch.path() / "repo");
  auto secondIo = restarted.io();
  const auto published = publish(secondIo, source);
  BOOST_CHECK_EQUAL(sourceLoads, 2U);
  BOOST_REQUIRE_GE(published.handle.parts.size(), 2U);
  BOOST_CHECK(published.handle.parts.front().publication.rootName == firstRoot);
  BOOST_CHECK(restarted.publishedWireDigests().count(
    firstRoot.toUri(ndn::name::UriFormat::CANONICAL)) == 0);
  const auto sealed = nativeOpenStoredModelHandle(handlePath, nativeFileKeyResolverFromKeyRing());
  const auto meta = nativeLoadStoredModelManifest(sealed, secondIo);
  BOOST_REQUIRE_EQUAL(meta.parts.size(), published.handle.parts.size());
  BOOST_CHECK_EQUAL(published.objectCount, meta.coverage.objectCount + 6U);
  auto metaOnlyIo = secondIo;
  const auto metaPrefix = sealed.rootName.getPrefix(-1);
  metaOnlyIo.fetch = [&](const auto& names) {
    for (const auto& name : names)
      BOOST_REQUIRE(metaPrefix.isPrefixOf(name));
    return secondIo.fetch(names);
  };
  const auto reopened = nativeOpenStoredPreparedModel(sealed, metaOnlyIo, control);
  const auto storedConfiguration = nativeStoredModelConfigurationIdentity(configuration);
  checkFingerprintEqual(fingerprint(loadedCatalog, storedConfiguration),
                        fingerprint(reopened.catalog, storedConfiguration), "multipart disk reopen");
  BOOST_TEST_MESSAGE("canonical weight parts=" << meta.parts.size()
                     << " bundles=" << meta.coverage.objectCount
                     << " material bytes=" << meta.coverage.materialBytes);
  for (const auto& part : meta.parts) {
    const auto selected = nativeExpandSelectedModelParts(sealed, secondIo, {part.partId});
    BOOST_REQUIRE_EQUAL(selected.size(), 1U);
    const auto& objects = selected.front().catalog.objects();
    BOOST_REQUIRE_EQUAL(objects.size(), part.objectCount);
    const auto& name = objects.at(selected.front().catalog.catalogId()).object.name;
    const auto material = nativeReadSelectedModelObject(selected, name, secondIo);
    const auto& receipt = reopened.bundleReceipts.at(name.toUri(ndn::name::UriFormat::CANONICAL));
    BOOST_CHECK_EQUAL(receipt.partId, part.partId);
    BOOST_CHECK_EQUAL(material.size(), receipt.plaintextBytes);
    BOOST_CHECK_EQUAL(digestOf(material), receipt.plaintextDigest);
  }

  auto wrongCoverage = meta;
  wrongCoverage.parts.front().catalogDigest = digestOf("unrelated authenticated coverage");
  wrongCoverage.parts.front().coverageDigest = wrongCoverage.parts.front().catalogDigest;
  const auto invalidPrefix = ndn::Name(sealed.producer).append("invalid-model").appendVersion(1);
  const auto index = nativeLoadStoredModelCatalog(sealed, secondIo);
  auto inputs = readAllObjects(sealed, index, secondIo);
  auto root = nativeParseJson(std::string(inputs.at("business-root").begin(),
                                         inputs.at("business-root").end()));
  for (const auto& [id, field] : {std::pair{"material-manifest", "materialManifestDataName"},
       {"material-receipt", "materialReceiptDataName"},
       {"prepared-metadata", "preparedMetadataDataName"}}) {
    root["metadata"][field] = nativeStoredModelObjectName(invalidPrefix, id)
      .toUri(ndn::name::UriFormat::CANONICAL);
  }
  inputs.at("business-root") = bytesOf(nativeCanonicalJson(root));
  inputs.at(STORED_MODEL_MANIFEST_OBJECT_ID) = bytesOf(nativeEncodeStoredModelManifest(wrongCoverage));
  auto input = inputs.begin();
  auto invalid = nativePublishStoredModel(keys, sealed.producer, sealed.repository, invalidPrefix,
    loadedCatalog.model.descriptor.modelDigest(), index.catalogId(), index.manifestId(),
    [&]() -> std::optional<NativeStoredModelInput> {
      if (input == inputs.end()) return std::nullopt;
      const auto item = input++;
      return NativeStoredModelInput{item->first, std::move(item->second)};
    }, secondIo);
  invalid.handle.parts = sealed.parts;
  BOOST_CHECK_EXCEPTION(nativeOpenStoredPreparedModel(invalid.handle, secondIo, control),
    std::invalid_argument, [](const auto& error) {
      return std::string(error.what()) == "DI_STORED_PREPARATION_PART_COVERAGE_DIGEST";
    });

  DiskRepository readyRepo(scratch.path() / "repo");
  auto readyIo = readyRepo.io();
  std::filesystem::remove(handlePath);
  const auto ready = publish(readyIo, []() -> NativeRequestCatalog {
    throw std::runtime_error("READY resume loaded the model source");
  });
  BOOST_CHECK_EQUAL(ready.objectCount, published.objectCount);
  BOOST_CHECK_EQUAL(readyRepo.committedPackets(), 0U);
  BOOST_CHECK(ready.handle.rootName == sealed.rootName);
  BOOST_REQUIRE_EQUAL(ready.handle.parts.size(), sealed.parts.size());
  for (std::size_t i = 0; i < sealed.parts.size(); ++i) {
    BOOST_CHECK(ready.handle.parts[i].masterKey == sealed.parts[i].masterKey);
    BOOST_CHECK(ready.handle.parts[i].publication.rootName == sealed.parts[i].publication.rootName);
  }
  BOOST_CHECK(std::filesystem::is_regular_file(handlePath));
}

/** C6/P1-1: a source-backed DeepSeek catalog publishes one stored model, then a
 * fresh disk-backed Repo instance reopens it by name and reproduces the exact
 * same candidate, role recipes, V2 plan and source digests without any model
 * bytes. It also verifies the sealed source-free configuration keeps the
 * versioned facts and only immutable source digests. */
BOOST_AUTO_TEST_CASE(ReopensTheSameLayoutFromAFreshDiskRepository)
{
  const auto& fixture = sourceFixture();
  const auto coldFingerprint = fingerprint(fixture.cold, fixture.storedConfiguration);
  ScratchRoot scratch;
  DiskRepository repository(scratch.path() / "repo");
  auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publication = publishStoredModel(keys, repository, fixture.cold,
                                              fixture.configuration);
  BOOST_CHECK_GT(publication.objectCount, 5U);
  BOOST_CHECK_GT(publication.packetGroups, 0U);
  BOOST_TEST_MESSAGE("spec272 stored-model publication: objects=" << publication.objectCount
                     << " groups=" << publication.packetGroups
                     << " wireBytes=" << publication.wireBytes
                     << " sourceBytes=" << publication.sourceBytes);

  // Read every original object once from the publishing instance so the fresh
  // instance's reads have an independent expected plaintext.
  const auto sourceObjects = nativeLoadStoredModelCatalog(publication.handle, io);
  const auto sourcePlaintext = readAllObjects(publication.handle, sourceObjects, io);
  BOOST_REQUIRE(!sourcePlaintext.empty());
  const auto publishedWires = repository.publishedWireDigests();

  // Fresh instance, fresh io: no in-process packet map is shared.
  DiskRepository restarted(scratch.path() / "repo");
  auto restartedIo = restarted.io();
  const auto reopenedObjects = nativeLoadStoredModelCatalog(publication.handle, restartedIo);
  const auto reopenedPlaintext = readAllObjects(publication.handle, reopenedObjects,
                                                restartedIo);
  BOOST_REQUIRE_EQUAL(reopenedPlaintext.size(), sourcePlaintext.size());
  for (const auto& item : sourcePlaintext) {
    const auto found = reopenedPlaintext.find(item.first);
    BOOST_REQUIRE(found != reopenedPlaintext.end());
    BOOST_CHECK_MESSAGE(found->second == item.second,
                        "object plaintext differs after restart: " << item.first);
  }
  BOOST_REQUIRE_EQUAL(reopenedObjects.objects().size(), sourceObjects.objects().size());
  for (const auto& item : sourceObjects.objects()) {
    const auto found = reopenedObjects.objects().find(item.first);
    BOOST_REQUIRE(found != reopenedObjects.objects().end());
    BOOST_CHECK(found->second.object.name.toUri(ndn::name::UriFormat::CANONICAL) ==
                item.second.object.name.toUri(ndn::name::UriFormat::CANONICAL));
    BOOST_CHECK_EQUAL(found->second.object.plaintextDigest,
                      item.second.object.plaintextDigest);
    BOOST_CHECK_EQUAL(found->second.object.ciphertextDigest,
                      item.second.object.ciphertextDigest);
  }

  // Every original packet is fetched by its recorded name from the fresh
  // instance and its wire content must equal the published wire.
  std::uint64_t comparedWires = 0;
  for (const auto& item : publishedWires) {
    const auto wires = restartedIo.fetch({ndn::Name(item.first)});
    BOOST_REQUIRE_EQUAL(wires.size(), 1U);
    BOOST_CHECK_EQUAL(digestOf(wires.front()), item.second);
    ++comparedWires;
  }
  BOOST_CHECK_EQUAL(comparedWires, publishedWires.size());
  BOOST_CHECK_GT(comparedWires, 5U);
  BOOST_TEST_MESSAGE("spec272 stored-model restart read-back: objects="
                     << reopenedPlaintext.size() << " packets=" << comparedWires
                     << " plaintext-objects-compared=" << sourcePlaintext.size());

  const auto reopened = nativeOpenStoredPreparedModel(publication.handle, restartedIo,
    assemblyControl(), nativeStoredCatalogReadLimit(fixture.configuration.size()));
  BOOST_CHECK(reopened.configurationJson == fixture.storedConfiguration);
  const auto reopenedFingerprint = fingerprint(reopened.catalog,
                                               reopened.configurationJson);
  checkFingerprintEqual(coldFingerprint, reopenedFingerprint, "fresh disk repository reopen");

  // The reopened catalog carries no source bytes; the layout still matches.
  const auto reopenedSource = reopened.catalog.preparation->sourceRefFor(
    reopened.catalog.model.descriptor);
  BOOST_REQUIRE(reopenedSource);
  BOOST_CHECK(reopenedSource->modelBytes.empty());
  BOOST_CHECK(reopenedSource->materialManifest != nullptr);
  BOOST_CHECK(!reopenedSource->preparedMetadataJson.empty());

  // Same descriptor schema, material manifest, receipt and prepared metadata
  // as the source-side preparation: the reopen consumes the sealed objects
  // instead of rebuilding them.
  BOOST_CHECK(reopened.catalog.model.descriptor.canonicalJson() ==
              fixture.cold.model.descriptor.canonicalJson());
  const auto coldSource = fixture.cold.preparation->sourceRefFor(
    fixture.cold.model.descriptor);
  BOOST_REQUIRE(coldSource && coldSource->materialManifest);
  BOOST_CHECK_EQUAL(reopened.publication.value().materialManifest->manifestDigest,
                    coldSource->materialManifest->manifestDigest);
  BOOST_CHECK_EQUAL(reopened.publication.value().preparedMetadataDigest,
                    nativePlanningDigest(coldSource->preparedMetadataJson));

  // The sealed source-free configuration keeps the versioned DeepSeek facts,
  // node ownership and state map, and only immutable source digests.
  const auto stored = nativeParseJson(reopened.configurationJson);
  BOOST_CHECK(stored.contains("deepseek_v41"));
  BOOST_CHECK(stored.contains("node_mapping"));
  BOOST_CHECK(stored.contains("state_inputs"));
  BOOST_CHECK(stored.contains("state_outputs"));
  BOOST_CHECK(stored.at("deepseek_v41") == fixture.catalog.json.at("deepseek_v41"));
  BOOST_CHECK(stored.at("node_mapping") == fixture.catalog.json.at("node_mapping"));
  BOOST_CHECK(stored.at("state_inputs") == fixture.catalog.json.at("state_inputs"));
  BOOST_CHECK(stored.at("state_outputs") == fixture.catalog.json.at("state_outputs"));
  BOOST_CHECK(!stored.at("source").contains("initializer_file"));
  BOOST_CHECK(!stored.contains("request_transfer_profiles"));
  BOOST_CHECK_EQUAL(stored.at("source").at("canonical_graph_digest").get<std::string>(),
                    fixture.cold.model.canonicalGraphDigest);
  BOOST_CHECK_EQUAL(stored.at("source").at("digest").get<std::string>(),
                    fixture.cold.model.canonicalSourceDigest);
  BOOST_CHECK_EQUAL(stored.at("source").size(), 4U);

  // The production Provider object-key index is built from the reopened
  // publication, not from source-process state.
  const auto index = nativeBuildStoredModelObjectKeyIndex(
    reopened.objects.publication(), reopened.objects, reopened.publication.value());
  BOOST_REQUIRE(index);
  BOOST_CHECK(!index->providerAssemblyMetadataNames.empty());
  BOOST_CHECK(!index->nonProviderObjectNames.empty());
  BOOST_CHECK_EQUAL(index->storedObjectsByName.size(), reopened.objects.objects().size());
  // The reopened Owner index selects each role's complete object set by name;
  // the role-scoped bundles are the ones sealed at publication time.
  const auto& reopenedRoles = reopened.catalog.planningCache->candidates.front().roles;
  BOOST_REQUIRE_EQUAL(reopenedRoles.size(), 2U);
  const auto role0Keys = nativeSelectModelObjectKeyDataNames(*index,
    reopenedRoles.at(0).nodeIndices);
  const auto role1Keys = nativeSelectModelObjectKeyDataNames(*index,
    reopenedRoles.at(1).nodeIndices);
  BOOST_CHECK(!role0Keys.empty());
  BOOST_CHECK(!role1Keys.empty());
  // Both assignments need the shared assembly metadata and the template; the
  // role-specific bundles are disjoint, which is what makes a complete
  // assignment selectable without pulling in the other role's weights.
  for (const auto& name : index->providerAssemblyMetadataNames) {
    BOOST_CHECK(role0Keys.count(name) == 1);
    BOOST_CHECK(role1Keys.count(name) == 1);
  }
  BOOST_CHECK(role0Keys != role1Keys);
  std::set<std::string> roleOnly0;
  std::set<std::string> roleOnly1;
  std::set_difference(role0Keys.begin(), role0Keys.end(), role1Keys.begin(), role1Keys.end(),
                      std::inserter(roleOnly0, roleOnly0.end()));
  std::set_difference(role1Keys.begin(), role1Keys.end(), role0Keys.begin(), role0Keys.end(),
                      std::inserter(roleOnly1, roleOnly1.end()));
  BOOST_CHECK(!roleOnly0.empty());
  BOOST_CHECK(!roleOnly1.empty());
}

/** C6/P1-1: a separate process reopens the same stored handle from the same
 * disk repository and reproduces the source-side candidate/recipe/plan digests
 * and every original packet byte. This is the Repo-restart boundary, not an
 * in-process re-read. */
BOOST_AUTO_TEST_CASE(ReopensInAFreshProcessAndMatchesTheSourcePreparation)
{
  const char* childDirectory = std::getenv(CHILD_DIR_ENV);
  if (childDirectory != nullptr && *childDirectory != '\0') return;  // parent-only case

  const auto& fixture = sourceFixture();
  const auto coldFingerprint = fingerprint(fixture.cold, fixture.storedConfiguration);
  ScratchRoot scratch;
  DiskRepository repository(scratch.path() / "repo");
  auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publication = publishStoredModel(keys, repository, fixture.cold,
                                              fixture.configuration);
  const auto objects = nativeLoadStoredModelCatalog(publication.handle, io);
  const auto plaintext = readAllObjects(publication.handle, objects, io);

  const auto handlePath = scratch.path() / "model.handle";
  nativeExportStoredModelHandle(publication.handle, handlePath);
  if (::chmod(handlePath.c_str(), S_IRUSR | S_IWUSR) != 0)
    fail("cannot restrict the private handle file");
  writeFile(scratch.path() / "expected-fingerprint.json",
            bytesOf(fingerprintJson(coldFingerprint)));
  NativeJson expectedObjects = NativeJson::object();
  for (const auto& item : plaintext)
    expectedObjects[item.first] = digestOf(item.second);
  const auto expectedWires = NativeJson(repository.publishedWireDigests());
  writeFile(scratch.path() / "expected-objects.json",
            bytesOf(nativeCanonicalJson(expectedObjects)));
  writeFile(scratch.path() / "expected-wires.json",
            bytesOf(nativeCanonicalJson(expectedWires)));

  const auto self = std::filesystem::read_symlink("/proc/self/exe").string();
  const auto logPath = (scratch.path() / "child.log").string();
  ::setenv(CHILD_DIR_ENV, scratch.path().c_str(), 1);
  const auto command = self +
    " --run_test=Spec272DeepSeekStoredModel/ChildReopensTheStoredModelReadBack"
    " --log_level=message > " + logPath + " 2>&1";
  const int status = std::system(command.c_str());
  ::unsetenv(CHILD_DIR_ENV);
  std::string childLog;
  if (std::filesystem::is_regular_file(logPath)) {
    const auto bytes = readFile(logPath);
    childLog.assign(bytes.begin(), bytes.end());
  }
  BOOST_REQUIRE_MESSAGE(status == 0,
    "child reopen process failed (" << status << "): " << childLog);

  const auto childFingerprintBytes = readFile(scratch.path() / CHILD_FINGERPRINT);
  const auto childFingerprint = std::string(childFingerprintBytes.begin(),
                                            childFingerprintBytes.end());
  const auto expectedFingerprintBytes = readFile(
    scratch.path() / "expected-fingerprint.json");
  const auto expectedFingerprint = std::string(expectedFingerprintBytes.begin(),
                                               expectedFingerprintBytes.end());
  BOOST_CHECK_MESSAGE(nativeCanonicalJson(nativeParseJson(childFingerprint)) ==
                        nativeCanonicalJson(nativeParseJson(expectedFingerprint)),
                      "fresh-process fingerprint differs from the source preparation");
  const auto countsBytes = readFile(scratch.path() / CHILD_COUNTS);
  const auto counts = nativeParseJson(std::string(countsBytes.begin(), countsBytes.end()));
  BOOST_CHECK_EQUAL(counts.at("wires").get<std::uint64_t>(), expectedWires.size());
  BOOST_CHECK_EQUAL(counts.at("objects").get<std::uint64_t>(), plaintext.size());
  BOOST_CHECK_EQUAL(counts.at("wires").get<std::uint64_t>(),
                    repository.committedPackets());
}

/** Child-side execution of the fresh-process reopen. It restores the private
 * handle from the exported file, rebuilds the Repo view from disk only, reads
 * every original packet by its recorded name and reopens the source-free
 * catalog, then reports the reproduced fingerprint. */
BOOST_AUTO_TEST_CASE(ChildReopensTheStoredModelReadBack, *boost::unit_test::disabled())
{
  const char* directoryValue = std::getenv(CHILD_DIR_ENV);
  BOOST_REQUIRE_MESSAGE(directoryValue != nullptr && *directoryValue != '\0',
                        "the parent reopen test must supply the scratch directory");
  const std::filesystem::path directory(directoryValue);
  const auto expectedBytes = readFile(directory / "expected-fingerprint.json");
  const auto expectedFingerprint = nativeParseJson(
    std::string(expectedBytes.begin(), expectedBytes.end()));
  const auto expectedObjectBytes = readFile(directory / "expected-objects.json");
  const auto expectedObjects = nativeParseJson(
    std::string(expectedObjectBytes.begin(), expectedObjectBytes.end()));
  const auto expectedWireBytes = readFile(directory / "expected-wires.json");
  const auto expectedWires = nativeParseJson(
    std::string(expectedWireBytes.begin(), expectedWireBytes.end()));

  const auto handle = nativeLoadStoredModelHandle(directory / "model.handle");
  DiskRepository repository(directory / "repo");
  auto io = repository.io();
  const auto objects = nativeLoadStoredModelCatalog(handle, io);
  const auto plaintext = readAllObjects(handle, objects, io);
  BOOST_REQUIRE_EQUAL(plaintext.size(), expectedObjects.size());
  for (const auto& item : expectedObjects.items()) {
    const auto found = plaintext.find(item.key());
    BOOST_REQUIRE(found != plaintext.end());
    BOOST_CHECK_EQUAL(digestOf(found->second), item.value().get<std::string>());
  }
  for (const auto& item : expectedWires.items()) {
    const auto wires = io.fetch({ndn::Name(item.key())});
    BOOST_REQUIRE_EQUAL(wires.size(), 1U);
    BOOST_CHECK_EQUAL(digestOf(wires.front()), item.value().get<std::string>());
  }

  const auto opened = nativeOpenStoredPreparedModel(handle, io, assemblyControl(),
    NATIVE_REQUEST_CATALOG_MAX_BYTES);
  const auto reopenedFingerprint = fingerprint(opened.catalog, opened.configurationJson);
  writeFile(directory / CHILD_FINGERPRINT,
            bytesOf(fingerprintJson(reopenedFingerprint)));
  const auto counts = NativeJson{{"wires", repository.fetchedPackets()},
                                 {"objects", plaintext.size()}};
  writeFile(directory / CHILD_COUNTS, bytesOf(nativeCanonicalJson(counts)));
  BOOST_CHECK_GT(repository.fetchedPackets(), 5U);
  BOOST_CHECK(!opened.catalog.planningCache->candidates.empty());
}

/** Negative: a stored packet whose content changes under the same Name is
 * rejected. The wire is re-signed with a valid DigestSha256 signature, so only
 * the pinned ciphertext/plaintext digest can catch it. */
BOOST_AUTO_TEST_CASE(RejectsPacketContentChangedUnderTheSameName)
{
  const auto& fixture = sourceFixture();
  ScratchRoot scratch;
  DiskRepository repository(scratch.path() / "repo");
  auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publication = publishStoredModel(keys, repository, fixture.cold,
                                              fixture.configuration);
  const auto objects = nativeLoadStoredModelCatalog(publication.handle, io);
  const auto target = objects.objects().find("material-receipt");
  BOOST_REQUIRE(target != objects.objects().end());

  // Rewrite one stored segment packet in place: same Name, different content,
  // freshly signed so the signature alone still verifies.
  const auto object = target->second.object;
  const auto segmentBytes = target->second.segmentBytes;
  std::vector<ndn::Name> names;
  const auto count = (object.ciphertextBytes + segmentBytes - 1) / segmentBytes;
  for (std::uint64_t index = 0; index < count; ++index) {
    auto name = object.name;
    name.appendSegment(index);
    names.push_back(std::move(name));
  }
  auto changed = io.fetch({names.front()}).front();
  ndn::Data data{ndn::Block(ndn::span<const std::uint8_t>(changed.data(), changed.size()))};
  Bytes content(data.getContent().value_begin(), data.getContent().value_end());
  BOOST_REQUIRE(!content.empty());
  content.front() ^= 0x01;
  data.setContent(content);
  ndn::KeyChain signer("pib-memory:", "tpm-memory:");
  signer.sign(data, ndn::security::signingWithSha256());
  const auto& wire = data.wireEncode();
  changed.assign(wire.begin(), wire.end());
  repository.overwrite(names.front(), changed);

  DiskRepository restarted(scratch.path() / "repo");
  auto restartedIo = restarted.io();
  BOOST_CHECK_THROW(
    nativeOpenStoredPreparedModel(publication.handle, restartedIo, assemblyControl(),
                                  nativeStoredCatalogReadLimit(fixture.configuration.size())),
    std::exception);
}

/** Negative: a coherent-looking but different index digest is rejected before
 * any object is admitted. */
BOOST_AUTO_TEST_CASE(RejectsTamperedIndexDigest)
{
  const auto& fixture = sourceFixture();
  ScratchRoot scratch;
  DiskRepository repository(scratch.path() / "repo");
  auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publication = publishStoredModel(keys, repository, fixture.cold,
                                              fixture.configuration);

  // Re-sign a modified index segment under its original Name; the pinned
  // index digest in the admitted root must still reject it.
  const auto rootWire = io.fetch({publication.handle.rootName}).front();
  const ndn::Data root{ndn::Block(ndn::span<const std::uint8_t>(rootWire.data(),
                                                              rootWire.size()))};
  const auto rootValue = nativeParseJson(std::string(
    reinterpret_cast<const char*>(root.getContent().value()), root.getContent().value_size()));
  const ndn::Name indexName(rootValue.at("indexName").get<std::string>());
  const auto indexBytes = rootValue.at("indexBytes").get<std::uint64_t>();
  const auto segmentBytes = rootValue.at("segmentBytes").get<std::uint64_t>();
  std::vector<ndn::Name> indexNames;
  const auto count = (indexBytes + segmentBytes - 1) / segmentBytes;
  for (std::uint64_t index = 0; index < count; ++index) {
    auto name = indexName;
    name.appendSegment(index);
    indexNames.push_back(std::move(name));
  }
  auto changed = io.fetch({indexNames.front()}).front();
  ndn::Data index{ndn::Block(ndn::span<const std::uint8_t>(changed.data(), changed.size()))};
  Bytes content(index.getContent().value_begin(), index.getContent().value_end());
  BOOST_REQUIRE(!content.empty());
  content.back() ^= 0x01;
  index.setContent(content);
  ndn::KeyChain signer("pib-memory:", "tpm-memory:");
  signer.sign(index, ndn::security::signingWithSha256());
  const auto& wire = index.wireEncode();
  changed.assign(wire.begin(), wire.end());
  repository.overwrite(indexNames.front(), changed);

  DiskRepository restarted(scratch.path() / "repo");
  auto restartedIo = restarted.io();
  BOOST_CHECK_THROW(nativeLoadStoredModelCatalog(publication.handle, restartedIo),
                    std::exception);
  BOOST_CHECK_THROW(
    nativeOpenStoredPreparedModel(publication.handle, restartedIo, assemblyControl(),
                                  nativeStoredCatalogReadLimit(fixture.configuration.size())),
    std::exception);
}

/** Negative: a stored catalog without the versioned deepseek_v41 facts section
 * is rejected; the residual prepared metadata cannot supply the facts. */
BOOST_AUTO_TEST_CASE(RejectsAStoredCatalogWithoutTheFactsSection)
{
  const auto& fixture = sourceFixture();
  ScratchRoot scratch;
  DiskRepository repository(scratch.path() / "repo");
  auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publication = publishStoredModel(keys, repository, fixture.cold,
                                              fixture.configuration);
  const auto plaintext = readAllObjects(publication.handle,
    nativeLoadStoredModelCatalog(publication.handle, io), io);

  auto stored = nativeParseJson(fixture.storedConfiguration);
  stored.erase("deepseek_v41");
  const auto modifiedConfiguration = nativeCanonicalJson(stored);
  const auto modifiedPublication = republishWithCatalogConfiguration(keys,
    scratch.path() / "repo2", fixture.cold.model.descriptor.modelDigest(), plaintext,
    modifiedConfiguration, publication.handle.rootName.getPrefix(-1));
  DiskRepository second(scratch.path() / "repo2");
  auto secondIo = second.io();
  std::string firstFailure;
  try {
    (void)nativeOpenStoredPreparedModel(modifiedPublication.handle, secondIo,
      assemblyControl(), nativeStoredCatalogReadLimit(modifiedConfiguration.size()));
    firstFailure = "no rejection";
  }
  catch (const std::exception& error) {
    firstFailure = error.what();
  }
  BOOST_TEST_MESSAGE("spec272 stored-model missing-facts negative: " << firstFailure);
  BOOST_CHECK(firstFailure.find("deepseek_v41") != std::string::npos);
  // The rejection is an admission decision: the residual Repo publication is
  // still fully readable and no partial prepared model was handed out.
  const auto residual = nativeLoadStoredModelCatalog(modifiedPublication.handle, secondIo);
  BOOST_CHECK_EQUAL(residual.objects().size(), plaintext.size());
  BOOST_CHECK_EQUAL(readAllObjects(modifiedPublication.handle, residual, secondIo).size(),
                    plaintext.size());
}

/** Negative: a sealed source-free catalog that disables a layer must not be
 * completed from the residual stored graph/material objects. */
BOOST_AUTO_TEST_CASE(RejectsADisabledLayerInsteadOfRestoringItFromStorage)
{
  const auto& fixture = sourceFixture();
  ScratchRoot scratch;
  DiskRepository repository(scratch.path() / "repo");
  auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publication = publishStoredModel(keys, repository, fixture.cold,
                                              fixture.configuration);
  const auto plaintext = readAllObjects(publication.handle,
    nativeLoadStoredModelCatalog(publication.handle, io), io);

  auto stored = nativeParseJson(fixture.storedConfiguration);
  // Disable layer 7 by removing its node ownership from the sealed catalog.
  // The residual stored graph, material objects and facts section still name
  // those nodes, so a layout must reject the contradiction instead of
  // re-deriving the disabled ownership from storage.
  NativeJson mapping = NativeJson::object();
  for (const auto& item : stored.at("node_mapping").items()) {
    if (item.key().rfind("layer-7", 0) == 0) continue;
    mapping[item.key()] = item.value();
  }
  stored["node_mapping"] = std::move(mapping);
  const auto modifiedConfiguration = nativeCanonicalJson(stored);
  const auto modifiedPublication = republishWithCatalogConfiguration(keys,
    scratch.path() / "repo2", fixture.cold.model.descriptor.modelDigest(), plaintext,
    modifiedConfiguration, publication.handle.rootName.getPrefix(-1));
  DiskRepository second(scratch.path() / "repo2");
  auto secondIo = second.io();
  std::string firstFailure;
  try {
    (void)nativeOpenStoredPreparedModel(modifiedPublication.handle, secondIo,
      assemblyControl(), nativeStoredCatalogReadLimit(modifiedConfiguration.size()));
    firstFailure = "no rejection";
  }
  catch (const std::exception& error) {
    firstFailure = error.what();
  }
  BOOST_TEST_MESSAGE("spec272 stored-model disabled-layer negative: " << firstFailure);
  BOOST_CHECK(firstFailure.find("node mapping does not cover the model facts exactly") !=
              std::string::npos);
  const auto residual = nativeLoadStoredModelCatalog(modifiedPublication.handle, secondIo);
  BOOST_CHECK_EQUAL(residual.objects().size(), plaintext.size());
  BOOST_CHECK_EQUAL(readAllObjects(modifiedPublication.handle, residual, secondIo).size(),
                    plaintext.size());
}

/** Negative: a sealed catalog that disables one state slot must reject the
 * residual state map instead of silently re-adding that slot from storage. */
BOOST_AUTO_TEST_CASE(RejectsADisabledStateSlotInsteadOfRestoringItFromStorage)
{
  const auto& fixture = sourceFixture();
  ScratchRoot scratch;
  DiskRepository repository(scratch.path() / "repo");
  auto io = repository.io();
  ndn::KeyChain keys("pib-memory:", "tpm-memory:");
  const auto publication = publishStoredModel(keys, repository, fixture.cold,
                                              fixture.configuration);
  const auto plaintext = readAllObjects(publication.handle,
    nativeLoadStoredModelCatalog(publication.handle, io), io);

  auto stored = nativeParseJson(fixture.storedConfiguration);
  auto facts = stored.at("deepseek_v41");
  auto layers = facts.at("layers");
  NativeJson kept = NativeJson::array();
  bool removed = false;
  for (const auto& slot : layers.at(4).at("stateSlots")) {
    if (!removed && slot.at("validRegion").at("kind") == "prefix-tail") {
      removed = true;
      continue;
    }
    kept.push_back(slot);
  }
  BOOST_REQUIRE(removed);
  layers.at(4)["stateSlots"] = kept;
  facts["layers"] = std::move(layers);
  stored["deepseek_v41"] = facts;
  const auto modifiedFacts = DeepSeekV41Facts::fromJson(nativeCanonicalJson(facts));
  stored["splitter"]["facts_digest"] = modifiedFacts.digest();
  const auto modifiedConfiguration = nativeCanonicalJson(stored);
  const auto modifiedPublication = republishWithCatalogConfiguration(keys,
    scratch.path() / "repo2", fixture.cold.model.descriptor.modelDigest(), plaintext,
    modifiedConfiguration, publication.handle.rootName.getPrefix(-1));
  DiskRepository second(scratch.path() / "repo2");
  auto secondIo = second.io();
  std::string firstFailure;
  try {
    (void)nativeOpenStoredPreparedModel(modifiedPublication.handle, secondIo,
      assemblyControl(), nativeStoredCatalogReadLimit(modifiedConfiguration.size()));
    firstFailure = "no rejection";
  }
  catch (const std::exception& error) {
    firstFailure = error.what();
  }
  BOOST_TEST_MESSAGE("spec272 stored-model disabled-state negative: " << firstFailure);
  BOOST_CHECK(firstFailure.find("does not cover every model-fact state slot") !=
              std::string::npos);
  const auto residual = nativeLoadStoredModelCatalog(modifiedPublication.handle, secondIo);
  BOOST_CHECK_EQUAL(residual.objects().size(), plaintext.size());
  BOOST_CHECK_EQUAL(readAllObjects(modifiedPublication.handle, residual, secondIo).size(),
                    plaintext.size());
}

BOOST_AUTO_TEST_SUITE_END()

} // namespace ndnsf::di
